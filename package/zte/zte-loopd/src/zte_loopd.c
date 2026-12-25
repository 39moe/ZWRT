// SPDX-License-Identifier: GPL-2.0-only
/*
 * zte-loopd - LAN loop detection
 *
 * Sends a broadcast frame out of every wired port of the LAN bridge. When a
 * frame of this unit comes back in on a wired port, that LAN has a loop: the
 * port is shut for some minutes and then tried again. The stock firmware does
 * the same in br_loopback.c, there with the bridge MAC as source as well.
 *
 * Never touched: Wi-Fi, PON, FTTR and WAN ports, ports with a VLAN or another
 * device on top, ports that zmesh-agent has isolated, and bridges with STP or
 * VLAN filtering. A frame that comes back on one of those is not looked at, so
 * a slave on both the fibre and a cable is no reason to shut its cable.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/filter.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <net/if.h>
#include <arpa/inet.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>

#ifndef PACKET_IGNORE_OUTGOING
#define PACKET_IGNORE_OUTGOING	23
#endif

#define BR_FORWARDING	3	/* linux/if_bridge.h does not go with musl */

#define PROBE_TYPE	0x88B5	/* IEEE 802 local experimental 1 */
#define PROBE_LEN	60
#define PROBE_F_FURTHER	0x01	/* the loop is not on the port this came from */
#define PROBE_F_CLAIM	0x02	/* I am about to shut one of two ports */

#define MAX_PORTS	16
#define WINDOW_MS	100	/* how long a frame may take to come back */
#define CLAIM_MS	300	/* time for another unit to say that it is first */
#define RIVAL_MS	1500	/* and to do it */
#define SAME_ROUNDS	3	/* rounds in a row before a port is shut */
#define DEFER_ROUNDS	10	/* the same while a unit behind it sees the loop */
#define UPLINK_ROUNDS	5	/* rounds between two looks at the uplink */
#define UPLINK_GONE	6	/* looks without a gateway before it is forgotten */

/* Frame after the Ethernet header; only the sender reads the ifindex */
struct probe {
	uint8_t		magic[4];
	uint8_t		id[8];		/* random, new at every start */
	uint32_t	ifindex;
	uint8_t		flags;
	char		name[IFNAMSIZ];	/* for whoever reads a capture */
} __attribute__((packed));

/* Entry of /sys/class/net/<bridge>/brforward, struct __fdb_entry */
struct fdb_entry {
	uint8_t		mac_addr[ETH_ALEN];
	uint8_t		port_no;
	uint8_t		is_local;
	uint32_t	ageing_timer_value;
	uint8_t		port_hi;
	uint8_t		pad0;
	uint16_t	unused;
};

struct port {
	char		name[IFNAMSIZ];
	int		ifindex;
	int		port_no;
	bool		seen;		/* still in the bridge */
	bool		watch;
	const char	*why;		/* why it is not watched */
	int		fd;

	bool		hit;		/* own frame came back in this round */
	bool		busy;		/* loop seen lately */
	bool		warned;
	unsigned int	hits;
	unsigned int	misses;
	uint64_t	further_ms;	/* a unit behind this port sees the loop */

	bool		shut;
	uint64_t	until_ms;
	char		peer[IFNAMSIZ];
};

static struct port ports[MAX_PORTS];
static size_t nports;

static const char *bridge = "br-lan";
static const char *state_file = "/var/run/zte-loopd.state";
static unsigned int interval_ms = 2000;
static unsigned int hold_ms = 300000;
static bool ap_mode;		/* the LAN leads to another router */
static bool any_port;		/* tests: virtual ports too */

static const uint8_t magic[4] = { 'Z', 'L', 'P', 'D' };
static uint8_t own_id[8];
static uint8_t own_mac[ETH_ALEN];
static int ctl_fd = -1;
static volatile sig_atomic_t stop;

static bool claiming;		/* waiting before one of two ports is shut */
static bool answered;		/* a unit that comes after us knows that */
static bool rival;		/* another unit does it first */

/* Port that leads to the default gateway; 0: none, -1: not one of ours */
static int uplink;
static int uplink_next;
static bool fibre_up;		/* slave: pon is in the bridge and has a link */

static uint64_t now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_BOOTTIME, &ts);
	return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static void sleep_ms(unsigned int ms)
{
	struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000 };

	if (!stop)
		nanosleep(&ts, NULL);
}

/* ---------------- sysfs and procfs ---------------- */

static bool net_read(const char *dev, const char *file, char *buf, size_t size)
{
	char path[96];
	ssize_t n;
	int fd;

	snprintf(path, sizeof(path), "/sys/class/net/%.15s/%s", dev, file);
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return false;
	n = read(fd, buf, size - 1);
	close(fd);
	if (n < 0)
		return false;
	buf[n] = '\0';
	buf[strcspn(buf, "\n")] = '\0';
	return true;
}

static long net_num(const char *dev, const char *file, long def)
{
	char buf[32];

	return net_read(dev, file, buf, sizeof(buf)) ? strtol(buf, NULL, 0) : def;
}

static bool net_has(const char *dev, const char *file)
{
	char path[96];

	snprintf(path, sizeof(path), "/sys/class/net/%.15s/%s", dev, file);
	return access(path, F_OK) == 0;
}

/* A VLAN or any other device on top of the port, besides the bridge */
static bool has_upper(const char *dev)
{
	char path[64];
	struct dirent *de;
	bool found = false;
	DIR *dir;

	snprintf(path, sizeof(path), "/sys/class/net/%.15s", dev);
	dir = opendir(path);
	if (!dir)
		return true;
	while (!found && (de = readdir(dir)))
		found = !strncmp(de->d_name, "upper_", 6) &&
			strcmp(de->d_name + 6, bridge);
	closedir(dir);
	return found;
}

/* A LAN socket of the box, and nothing else */
static bool is_wired(const char *dev)
{
	static const char *const never[] = { "wan", "pon", "fttr" };
	char path[64], line[64];
	bool wired = true;
	size_t i;
	FILE *fp;

	for (i = 0; i < sizeof(never) / sizeof(never[0]); i++)
		if (!strncmp(dev, never[i], strlen(never[i])))
			return false;
	if (net_has(dev, "phy80211") || net_has(dev, "wireless"))
		return false;
	if (any_port)
		return true;
	if (!net_has(dev, "device"))
		return false;
	snprintf(path, sizeof(path), "/sys/class/net/%.15s/uevent", dev);
	fp = fopen(path, "re");
	if (!fp)
		return false;
	while (fgets(line, sizeof(line), fp))
		if (!strncmp(line, "DEVTYPE=", 8) && strcmp(line, "DEVTYPE=dsa\n"))
			wired = false;
	fclose(fp);
	return wired;
}

/* br-lan itself or a VLAN on it */
static bool on_bridge(const char *dev)
{
	size_t n = strlen(bridge);

	return !strncmp(dev, bridge, n) && (dev[n] == '\0' || dev[n] == '.');
}

static bool parse_mac(const char *s, uint8_t mac[ETH_ALEN])
{
	return sscanf(s, "%hhx:%hhx:%hhx:%hhx:%hhx:%hhx", &mac[0], &mac[1], &mac[2],
		      &mac[3], &mac[4], &mac[5]) == ETH_ALEN;
}

/*
 * MAC of the default gateway, or of the PPPoE server, behind the bridge.
 * Returns 1, 0 when it is not known at the moment, -1 when there is none.
 */
static int gateway_mac(uint8_t mac[ETH_ALEN])
{
	unsigned int dst, gw, flags, mask;
	char line[256], dev[IFNAMSIZ], ip[64], hw[32];
	struct in_addr addr = { 0 };
	bool found = false;
	FILE *fp;

	fp = fopen("/proc/net/pppoe", "re");
	if (fp) {
		while (!found && fgets(line, sizeof(line), fp))
			found = sscanf(line, "%*s %31s %15s", hw, dev) == 2 &&
				on_bridge(dev) && parse_mac(hw, mac);
		fclose(fp);
		if (found)
			return 1;
	}

	fp = fopen("/proc/net/route", "re");
	if (!fp)
		return 0;
	while (!found && fgets(line, sizeof(line), fp))
		if (sscanf(line, "%15s %x %x %x %*s %*s %*s %x", dev, &dst, &gw,
			   &flags, &mask) == 5 &&
		    !dst && !mask && gw && on_bridge(dev)) {
			addr.s_addr = gw;
			found = true;
		}
	fclose(fp);
	if (!found)
		return -1;

	fp = fopen("/proc/net/arp", "re");
	if (!fp)
		return 0;
	found = false;
	while (!found && fgets(line, sizeof(line), fp))
		found = sscanf(line, "%63s %*s %x %31s %*s %15s", ip, &flags, hw, dev) == 4 &&
			(flags & 0x2) && !strcmp(ip, inet_ntoa(addr)) &&
			on_bridge(dev) && parse_mac(hw, mac);
	fclose(fp);
	return found;
}

/* Where the bridge has seen mac last: 0 unknown, -1 not one of our ports */
static int fdb_port(const uint8_t mac[ETH_ALEN])
{
	struct fdb_entry e;
	char path[64];
	int found = 0;
	size_t i;
	FILE *fp;

	snprintf(path, sizeof(path), "/sys/class/net/%.15s/brforward", bridge);
	fp = fopen(path, "re");
	if (!fp)
		return 0;
	while (!found && fread(&e, sizeof(e), 1, fp) == 1) {
		if (e.is_local || memcmp(e.mac_addr, mac, ETH_ALEN))
			continue;
		found = -1;
		for (i = 0; i < nports; i++)
			if (ports[i].port_no == (e.port_no | e.port_hi << 8))
				found = ports[i].ifindex;
	}
	fclose(fp);
	return found;
}

/* ---------------- ports ---------------- */

static bool port_up(const char *name, bool up)
{
	struct ifreq ifr;

	memset(&ifr, 0, sizeof(ifr));
	snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", name);
	if (ioctl(ctl_fd, SIOCGIFFLAGS, &ifr))
		return false;
	if (!!(ifr.ifr_flags & IFF_UP) == up)
		return true;
	ifr.ifr_flags = (short)(up ? ifr.ifr_flags | IFF_UP : ifr.ifr_flags & ~IFF_UP);
	return !ioctl(ctl_fd, SIOCSIFFLAGS, &ifr);
}

static bool is_up(const char *name)
{
	return net_num(name, "flags", 0) & IFF_UP;
}

static void port_reset(struct port *p)
{
	p->hit = false;
	p->busy = false;
	p->warned = false;
	p->hits = 0;
	p->misses = 0;
	p->further_ms = 0;
}

static struct port *port_by_index(int ifindex)
{
	size_t i;

	for (i = 0; i < nports; i++)
		if (ports[i].ifindex == ifindex)
			return &ports[i];
	return NULL;
}

/*
 * What goes on, for people and for the next start: a port that is still shut
 * after a crash is brought up again there.
 */
static void write_state(const char *bridge_why)
{
	static char last[2048];
	char buf[2048], tmp[128];
	const struct port *up = port_by_index(uplink);
	size_t n = 0, i;
	FILE *fp;

#define ADD(...) do { \
	if (n < sizeof(buf)) \
		n += (size_t)snprintf(buf + n, sizeof(buf) - n, __VA_ARGS__); \
} while (0)
	ADD("bridge %s %s\n", bridge, bridge_why ? bridge_why : "watched");
	if (uplink)
		ADD("uplink %s\n", up ? up->name : "other");
	else if (fibre_up)
		ADD("uplink pon\n");
	for (i = 0; i < nports; i++) {
		const struct port *p = &ports[i];

		if (p->shut)
			ADD("port %s shut, loop with %s, until uptime %llu\n", p->name,
			    p->peer, (unsigned long long)(p->until_ms / 1000));
		else if (!p->watch)
			ADD("port %s not watched: %s\n", p->name, p->why);
		else
			ADD("port %s %s\n", p->name, p->busy ? "loop" : "ok");
	}
#undef ADD
	if (!strcmp(buf, last))
		return;
	snprintf(tmp, sizeof(tmp), "%.120s.new", state_file);
	fp = fopen(tmp, "we");
	if (!fp)
		return;
	fputs(buf, fp);
	if (!fclose(fp) && !rename(tmp, state_file))
		strcpy(last, buf);
}

static void recover(void)
{
	char line[128], name[IFNAMSIZ];
	FILE *fp = fopen(state_file, "re");

	if (!fp)
		return;
	while (fgets(line, sizeof(line), fp))
		if (sscanf(line, "port %15s shut", name) == 1 && strstr(line, " shut,"))
			port_up(name, true);
	fclose(fp);
}

/* NULL: watch the ports of the bridge */
static const char *scan(void)
{
	const char *bridge_why = NULL;
	char path[64], mac[32];
	struct dirent *de;
	uint64_t now = now_ms();
	size_t i, k;
	DIR *dir;

	if (net_num(bridge, "bridge/stp_state", 0))
		bridge_why = "not watched: STP is on";
	else if (net_num(bridge, "bridge/vlan_filtering", 0))
		bridge_why = "not watched: VLAN filtering is on";
	else if (!net_read(bridge, "address", mac, sizeof(mac)) || !parse_mac(mac, own_mac))
		bridge_why = "not there";
	else if (!net_has(bridge, "bridge"))
		bridge_why = "not watched: not a bridge";

	fibre_up = false;
	for (i = 0; i < nports; i++)
		ports[i].seen = false;
	snprintf(path, sizeof(path), "/sys/class/net/%.15s/brif", bridge);
	dir = opendir(path);
	while (dir && (de = readdir(dir))) {
		struct port *p;
		int ifindex;

		if (de->d_name[0] == '.')
			continue;
		if (!strcmp(de->d_name, "pon"))
			fibre_up = net_num("pon", "carrier", 0) == 1;
		ifindex = (int)net_num(de->d_name, "ifindex", 0);
		if (!ifindex)
			continue;
		p = port_by_index(ifindex);
		if (!p) {
			if (nports == MAX_PORTS || !is_wired(de->d_name))
				continue;
			p = &ports[nports++];
			memset(p, 0, sizeof(*p));
			p->ifindex = ifindex;
			p->fd = -1;
		}
		p->seen = true;
		snprintf(p->name, sizeof(p->name), "%.15s", de->d_name);
		p->port_no = (int)net_num(p->name, "brport/port_no", 0);

		if (p->shut && is_up(p->name)) {
			syslog(LOG_NOTICE, "%s was brought up again, watching it", p->name);
			p->shut = false;
		}
		if (p->shut && now >= p->until_ms) {
			syslog(LOG_NOTICE, "%s is on again, looking for the loop", p->name);
			p->shut = false;
			port_up(p->name, true);
		}

		p->why = NULL;
		if (bridge_why)
			p->why = "see bridge";
		else if (net_num(p->name, "carrier", 0) != 1)
			p->why = "no link";
		else if (net_num(p->name, "brport/state", 0) != BR_FORWARDING)
			p->why = "not forwarding";
		else if (net_num(p->name, "brport/isolated", 0))
			p->why = "isolated";
		else if (has_upper(p->name))
			p->why = "VLAN or other device on it";
		if (p->why || !p->watch)
			port_reset(p);
		p->watch = !p->why && !p->shut;
	}
	if (dir)
		closedir(dir);

	for (i = 0, k = 0; i < nports; i++) {
		if (!ports[i].seen) {
			/* Not a LAN port any more, whoever has it now needs it up */
			if (ports[i].shut)
				port_up(ports[i].name, true);
			continue;
		}
		if (i != k)
			ports[k] = ports[i];
		k++;
	}
	nports = k;
	return bridge_why;
}

/* ---------------- probes ---------------- */

/* Probes without a VLAN tag; others: only flagged ones of other units */
static bool set_filter(int fd, bool others)
{
	const uint32_t flags = ETH_HLEN + offsetof(struct probe, flags);
	const uint32_t id = ETH_HLEN + offsetof(struct probe, id);
	uint32_t own;

	memcpy(&own, own_id, sizeof(own));
	struct sock_filter code[] = {
		BPF_STMT(BPF_LD | BPF_H | BPF_ABS, 12),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, PROBE_TYPE, 0, 8),
		BPF_STMT(BPF_LD | BPF_B | BPF_ABS,
			 (uint32_t)(SKF_AD_OFF + SKF_AD_VLAN_TAG_PRESENT)),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 0, 0, 6),
		BPF_JUMP(BPF_JMP | BPF_JA, others ? 0 : 4, 0, 0),
		BPF_STMT(BPF_LD | BPF_B | BPF_ABS, flags),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 0, 3, 0),
		BPF_STMT(BPF_LD | BPF_W | BPF_ABS, id),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, ntohl(own), 1, 0),
		BPF_STMT(BPF_RET | BPF_K, PROBE_LEN),
		BPF_STMT(BPF_RET | BPF_K, 0),
	};
	struct sock_fprog prog = { sizeof(code) / sizeof(code[0]), code };

	return !setsockopt(fd, SOL_SOCKET, SO_ATTACH_FILTER, &prog, sizeof(prog));
}

static void port_close(struct port *p)
{
	if (p->fd >= 0)
		close(p->fd);
	p->fd = -1;
}

/*
 * ETH_P_ALL, as the bridge takes the frames before anyone who asks for one
 * type. Open only while we listen, so that it costs nothing otherwise.
 */
static bool port_open(struct port *p)
{
	struct sockaddr_ll sll = {
		.sll_family = AF_PACKET,
		.sll_protocol = htons(ETH_P_ALL),
		.sll_ifindex = p->ifindex,
	};
	int one = 1;

	p->fd = socket(AF_PACKET, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (p->fd >= 0 && set_filter(p->fd, false) &&
	    !setsockopt(p->fd, SOL_PACKET, PACKET_IGNORE_OUTGOING, &one, sizeof(one)) &&
	    !bind(p->fd, (struct sockaddr *)&sll, sizeof(sll)))
		return true;
	port_close(p);
	return false;
}

static void probe_send(const struct port *p, uint8_t flags)
{
	uint8_t frame[PROBE_LEN] = { 0 };
	struct ethhdr *eh = (struct ethhdr *)frame;
	struct probe pr = { .ifindex = (uint32_t)p->ifindex };

	memset(eh->h_dest, 0xff, ETH_ALEN);
	memcpy(eh->h_source, own_mac, ETH_ALEN);
	eh->h_proto = htons(PROBE_TYPE);
	memcpy(pr.magic, magic, sizeof(pr.magic));
	memcpy(pr.id, own_id, sizeof(pr.id));
	pr.flags = flags;
	memcpy(pr.name, p->name, sizeof(pr.name));
	memcpy(frame + ETH_HLEN, &pr, sizeof(pr));
	if (send(p->fd, frame, sizeof(frame), 0) < 0 && errno != ENOBUFS && errno != EAGAIN)
		syslog(LOG_DEBUG, "%s: send: %s", p->name, strerror(errno));
}

static void send_further(void)
{
	size_t i;

	for (i = 0; i < nports; i++)
		if (ports[i].fd >= 0 && !ports[i].busy)
			probe_send(&ports[i], PROBE_F_FURTHER);
}

static void send_claim(void)
{
	size_t i;

	for (i = 0; i < nports; i++)
		if (ports[i].fd >= 0 && ports[i].busy)
			probe_send(&ports[i], PROBE_F_CLAIM);
}

/*
 * Read what comes in on the open ports. Returns true at once when a frame
 * came back on another port than it went out of, and which two these were.
 */
static bool collect(unsigned int ms, struct port **a, struct port **b)
{
	uint64_t end = now_ms() + ms, now;

	while (!stop && (now = now_ms()) < end) {
		struct pollfd pfd[MAX_PORTS];
		struct port *who[MAX_PORTS];
		nfds_t n = 0, k;
		size_t i;

		for (i = 0; i < nports; i++) {
			if (ports[i].fd < 0)
				continue;
			pfd[n].fd = ports[i].fd;
			pfd[n].events = POLLIN;
			who[n++] = &ports[i];
		}
		if (poll(pfd, n, (int)(end - now)) <= 0)
			continue;
		for (k = 0; k < n; k++) {
			uint8_t frame[PROBE_LEN];
			struct port *rx = who[k], *tx;
			struct probe pr;
			ssize_t len;

			if (!pfd[k].revents)
				continue;
			len = recv(rx->fd, frame, sizeof(frame), 0);
			if (len < 0 && errno != EAGAIN && errno != EINTR) {
				port_close(rx);		/* the link went down */
				continue;
			}
			if (len < (ssize_t)(ETH_HLEN + sizeof(pr)))
				continue;
			memcpy(&pr, frame + ETH_HLEN, sizeof(pr));
			if (memcmp(pr.magic, magic, sizeof(pr.magic)))
				continue;
			if (memcmp(pr.id, own_id, sizeof(pr.id))) {
				if (pr.flags & PROBE_F_FURTHER)
					rx->further_ms = now;
				if (!(pr.flags & PROBE_F_CLAIM))
					continue;
				if (memcmp(pr.id, own_id, sizeof(pr.id)) < 0) {
					rival = true;
				} else if (claiming && !answered) {
					answered = true;
					send_claim();
				}
				continue;
			}
			tx = port_by_index((int)pr.ifindex);
			if (!tx || !tx->watch)
				continue;
			if (tx != rx) {
				if (!a)
					continue;
				*a = tx;
				*b = rx;
				return true;
			}
			/* One is enough, in a storm there are thousands */
			if (!rx->hit)
				set_filter(rx->fd, true);
			rx->hit = true;
		}
	}
	return false;
}

static void close_all(void)
{
	size_t i;

	for (i = 0; i < nports; i++)
		port_close(&ports[i]);
}

/* One frame out of every port, then listen; see collect() */
static bool probe_round(struct port **a, struct port **b)
{
	bool any_busy = false;
	size_t i;

	close_all();
	for (i = 0; i < nports; i++) {
		ports[i].hit = false;
		if (ports[i].watch && port_open(&ports[i]))
			any_busy |= ports[i].busy;
	}
	for (i = 0; i < nports; i++)
		if (ports[i].fd >= 0)
			probe_send(&ports[i],
				   any_busy && !ports[i].busy ? PROBE_F_FURTHER : 0);
	return collect(WINDOW_MS, a, b);
}

static void shut(struct port *p, const char *peer)
{
	port_reset(p);
	port_close(p);
	p->watch = false;
	p->why = "no link";
	p->shut = true;
	p->until_ms = now_ms() + hold_ms;
	snprintf(p->peer, sizeof(p->peer), "%s", peer);
	write_state(NULL);	/* first, see recover() */
	if (port_up(p->name, false)) {
		if (strcmp(p->name, peer))
			syslog(LOG_WARNING, "loop between %s and %s: %s is off for %u s",
			       peer, p->name, p->name, hold_ms / 1000);
		else
			syslog(LOG_WARNING, "loop behind %s: %s is off for %u s",
			       p->name, p->name, hold_ms / 1000);
		return;
	}
	syslog(LOG_ERR, "loop on %s, but it cannot be switched off: %s", p->name,
	       strerror(errno));
	p->shut = false;
}

/* Two ports in one loop: one of them is enough, and never the uplink */
static bool handle_pair(struct port *a, struct port *b)
{
	struct port *victim, *a2, *b2;
	size_t i;

	a->busy = true;
	b->busy = true;
	/*
	 * Another unit may be the other half of this loop and see it as well. If
	 * both shut a port, that could cut the two apart. So they tell each other,
	 * the lower ID goes first and the other one finds no loop any more.
	 */
	for (i = 0; i < nports; i++)
		if (ports[i].fd >= 0)
			set_filter(ports[i].fd, true);
	rival = false;
	answered = false;
	claiming = true;
	send_claim();
	collect(CLAIM_MS, NULL, NULL);
	if (rival)
		collect(RIVAL_MS, NULL, NULL);
	claiming = false;
	if (stop || !probe_round(&a2, &b2))
		return false;
	if (a2->ifindex == uplink)
		victim = b2;
	else if (b2->ifindex == uplink)
		victim = a2;
	else
		victim = strcmp(a2->name, b2->name) > 0 ? a2 : b2;
	shut(victim, victim == a2 ? b2->name : a2->name);
	return true;
}

/*
 * Not known yet, for example right after the start: any port may be the one to
 * the main router when there is one on the LAN, unless the fibre leads to it.
 */
static bool uplink_open(void)
{
	uint8_t mac[ETH_ALEN];

	return !uplink && !fibre_up && (ap_mode || gateway_mac(mac) >= 0);
}

/* A loop in what is connected to one port */
static void handle_same(struct port *p)
{
	if (!p->hit) {
		if (p->busy && ++p->misses >= 2) {
			if (p->warned)
				syslog(LOG_NOTICE, "the loop behind %s is gone", p->name);
			port_reset(p);
		}
		return;
	}
	p->busy = true;
	p->misses = 0;
	if (++p->hits < SAME_ROUNDS)
		return;
	/* On the way to the main router: as the stock ETH5, only tell */
	if (p->ifindex == uplink || uplink_open()) {
		if (!p->warned)
			syslog(LOG_WARNING,
			       "loop behind %s: left on, it %s to the main router",
			       p->name, uplink ? "leads" : "may lead");
		p->warned = true;
		return;
	}
	/* A unit behind this port is nearer to the loop and shuts less */
	if (p->further_ms && p->hits < DEFER_ROUNDS &&
	    now_ms() - p->further_ms < 2ULL * interval_ms + 1000)
		return;
	shut(p, p->name);
}

/*
 * A loop moves the gateway in the bridge table to the port it is on. So that
 * port does not count, and what is new has to be seen twice. main() calls this
 * in rounds with a loop only as long as the uplink is not known.
 */
static void uplink_update(void)
{
	static unsigned int none;
	const struct port *old = port_by_index(uplink), *p;
	uint8_t mac[ETH_ALEN];
	int cur = gateway_mac(mac);

	none = cur < 0 ? none + 1 : 0;
	if (none >= UPLINK_GONE)
		uplink = 0;
	if (cur <= 0)
		return;
	cur = fdb_port(mac);
	p = port_by_index(cur);
	if (p && p->busy)
		return;
	if (!cur || cur == uplink) {
		uplink_next = 0;
		return;
	}
	if ((old && !old->watch) || cur == uplink_next) {
		uplink = cur;
		uplink_next = 0;
	} else {
		uplink_next = cur;
	}
}

static void on_signal(int sig)
{
	(void)sig;
	stop = 1;
}

static int usage(const char *prog)
{
	fprintf(stderr,
		"Usage: %s [-b bridge] [-i interval_ms] [-t off_s] [-a] [-s state_file] [-v] [-V]\n"
		"  -a  the LAN leads to another router (access point, mesh node)\n"
		"  -v  log to stderr as well\n"
		"  -V  watch virtual ports too (tests)\n", prog);
	return 2;
}

static bool num_arg(const char *s, unsigned long min, unsigned long max, unsigned int *out)
{
	char *end;
	unsigned long v = strtoul(s, &end, 10);

	if (*s < '0' || *s > '9' || *end || v < min || v > max)
		return false;
	*out = (unsigned int)v;
	return true;
}

int main(int argc, char **argv)
{
	struct sigaction sa = { .sa_handler = on_signal };
	unsigned int hold_s = hold_ms / 1000, round = 0;
	const char *bridge_why, *said = "";
	int opt, log_opt = LOG_PID, lock;
	char path[128];
	size_t i;

	while ((opt = getopt(argc, argv, "b:i:t:as:vV")) != -1) {
		bool ok = true;

		switch (opt) {
		case 'b':
			bridge = optarg;
			ok = *bridge && strlen(bridge) < IFNAMSIZ && !strchr(bridge, '/');
			break;
		case 'i':
			ok = num_arg(optarg, 200, 60000, &interval_ms);
			break;
		case 't':
			ok = num_arg(optarg, 1, 86400, &hold_s);
			break;
		case 'a':
			ap_mode = true;
			break;
		case 's':
			state_file = optarg;
			break;
		case 'v':
			log_opt |= LOG_PERROR;
			break;
		case 'V':
			any_port = true;
			break;
		default:
			ok = false;
		}
		if (!ok)
			return usage(argv[0]);
	}
	if (optind < argc)
		return usage(argv[0]);
	hold_ms = hold_s * 1000;

	snprintf(path, sizeof(path), "%.120s.lock", state_file);
	lock = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
	if (lock < 0 || flock(lock, LOCK_EX | LOCK_NB)) {
		fprintf(stderr, "%s: %s: %s\n", argv[0], path,
			lock < 0 ? strerror(errno) : "already running");
		return 1;
	}
	ctl_fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (ctl_fd < 0 || getrandom(own_id, sizeof(own_id), 0) != sizeof(own_id)) {
		perror(argv[0]);
		return 1;
	}
	openlog("zte-loopd", log_opt, LOG_DAEMON);
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);
	recover();

	while (!stop) {
		struct port *a, *b;
		bool clean = true, busy = false, fresh = false, look;

		close_all();
		bridge_why = scan();
		if (bridge_why != said) {
			syslog(LOG_INFO, "%s %s", bridge,
			       bridge_why ? bridge_why : "watched for loops");
			said = bridge_why;
		}
		if (!bridge_why && probe_round(&a, &b)) {
			if (handle_pair(a, b))
				continue;
			clean = false;
		} else if (!bridge_why) {
			for (i = 0; i < nports && !stop; i++) {
				struct port *p = &ports[i];

				if (!p->watch)
					continue;
				fresh |= p->hit && !p->busy;
				handle_same(p);
				clean &= !p->busy;
			}
		}
		if (clean)
			look = round++ % UPLINK_ROUNDS == 0 || (!uplink && uplink_next);
		else
			look = !uplink;
		if (!bridge_why && look)
			uplink_update();
		write_state(bridge_why);

		for (i = 0; i < nports; i++) {
			if (ports[i].fd >= 0)
				set_filter(ports[i].fd, true);
			busy |= ports[i].busy;
		}
		if (busy) {
			/* Tell the units before us, and hear those behind us */
			if (fresh)
				send_further();
			collect(interval_ms / 2, NULL, NULL);
			send_further();
			collect(interval_ms / 2, NULL, NULL);
		} else {
			close_all();
			sleep_ms(interval_ms);
		}
	}

	for (i = 0; i < nports; i++)
		if (ports[i].shut)
			port_up(ports[i].name, true);
	unlink(state_file);
	return 0;
}
