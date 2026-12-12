'use strict';
'require baseclass';

/*
 * Built-in demo dataset for luci-app-zte-audit.
 *
 * This module is ONLY used when the real ubus object "zte.audit" cannot be
 * reached (development, UI review, screenshots). The page always shows a
 * warning banner and a "demo data" pill while these values are rendered,
 * and switches back to real data automatically as soon as the backend
 * answers again. Data is deterministic so screenshots are reproducible.
 */

var DEVICE_SEED = [
	{
		mac: 'aa:bb:cc:11:22:01', ip: '192.0.2.101', hostname: 'MacBook-Pro-14',
		hw_rx: 12884901888, hw_tx: 2147483648,
		apps: [['Safari', 1260], ['Visual Studio Code', 420], ['Spotify', 260], ['Zoom', 140]],
		domains: [['github.com', 520], ['api.spotify.com', 240], ['zoom.us', 130], ['apple.com', 110]]
	},
	{
		mac: 'aa:bb:cc:11:22:02', ip: '192.0.2.102', hostname: 'iPhone-15',
		hw_rx: 3221225472, hw_tx: 734003200,
		apps: [['哔哩哔哩', 980], ['微信', 640], ['抖音', 520], ['网易云音乐', 210]],
		domains: [['api.bilibili.com', 460], ['weixin.qq.com', 320], ['www.douyin.com', 250], ['music.163.com', 120]]
	},
	{
		mac: 'aa:bb:cc:11:22:03', ip: '192.0.2.103', hostname: 'Living-Room-TV',
		hw_rx: 42949672960, hw_tx: 1073741824,
		apps: [['爱奇艺', 720], ['YouTube', 480], ['哔哩哔哩', 310], ['Netflix', 180]],
		domains: [['iqiyi.com', 360], ['youtube.com', 240], ['api.bilibili.com', 180], ['nflxvideo.net', 120]]
	},
	{
		mac: 'aa:bb:cc:11:22:04', ip: '192.0.2.104', hostname: 'iPad-Air',
		hw_rx: 5368709120, hw_tx: 536870912,
		apps: [['YouTube', 340], ['Safari', 220], ['Notability', 80], ['微信', 60]],
		domains: [['youtube.com', 180], ['google.com', 120], ['weixin.qq.com', 70], ['apple.com', 50]]
	},
	{
		mac: 'aa:bb:cc:11:22:05', ip: '192.0.2.105', hostname: 'NAS-Synology',
		hw_rx: 2147483648, hw_tx: 68719476736,
		apps: [['Synology Drive', 410], ['Docker Hub', 210], ['Plex', 160]],
		domains: [['docker.io', 180], ['plex.tv', 140], ['synology.com', 90], ['github.com', 60]]
	},
	{
		mac: 'aa:bb:cc:11:22:06', ip: '192.0.2.106', hostname: 'Work-Laptop',
		hw_rx: 1610612736, hw_tx: 268435456,
		apps: [['Microsoft Teams', 290], ['GitHub', 180], ['Slack', 120], ['Outlook', 90]],
		domains: [['teams.microsoft.com', 220], ['github.com', 160], ['slack.com', 100], ['office.com', 80]]
	},
	{
		mac: 'aa:bb:cc:11:22:07', ip: '192.0.2.107', hostname: 'Smart-Speaker',
		hw_rx: 268435456, hw_tx: 33554432,
		apps: [['小爱同学', 120], ['QQ音乐', 60]],
		domains: [['xiaomi.com', 90], ['y.qq.com', 50]]
	}
];

var DOMAIN_POOL = [];
var APP_POOL = [];
var ENGINE_PROFILE = [
	{ engine: 'tls', weight: 46 },
	{ engine: 'http', weight: 21 },
	{ engine: 'dns', weight: 19 },
	{ engine: 'quic_meta', weight: 6 },
	{ engine: 'quic', weight: 6 },
	{ engine: 'unknown', weight: 5 }
];

var HEAD_SEQ = 18452;
var RING_SIZE = 4096;
var RING_USED = 3120;
var DROPPED = 12;
var RECORD_COUNT = 320;

var cached = null;

function nowSec() {
	return Math.floor(Date.now() / 1000);
}

function pad2(v) {
	var n = Math.floor(Number(v) || 0);
	return (n < 10 ? '0' : '') + n;
}

function formatTime(ts) {
	var d = new Date(ts * 1000);
	return d.getFullYear() + '-' + pad2(d.getMonth() + 1) + '-' + pad2(d.getDate()) +
		' ' + pad2(d.getHours()) + ':' + pad2(d.getMinutes()) + ':' + pad2(d.getSeconds());
}

/* Deterministic PRNG (mulberry32) so every page load shows the same demo. */
function makeRng(seed) {
	var a = seed >>> 0;
	return function() {
		a = (a + 0x6D2B79F5) >>> 0;
		var t = a;
		t = Math.imul(t ^ (t >>> 15), t | 1);
		t ^= t + Math.imul(t ^ (t >>> 7), t | 61);
		return ((t ^ (t >>> 14)) >>> 0) / 4294967296;
	};
}

function pick(rng, arr) {
	return arr[Math.floor(rng() * arr.length) % arr.length];
}

function build() {
	if (cached)
		return cached;

	var created = nowSec();
	var rng = makeRng(0x5EEDA0D1);
	var devices = DEVICE_SEED.map(function(seed, idx) {
		var totalHits = 0;
		seed.apps.forEach(function(a) { totalHits += a[1]; });
		var apps = seed.apps.map(function(a, j) {
			var hits = a[1];
			var rx = Math.round(seed.hw_rx * hits / totalHits);
			var tx = Math.round(seed.hw_tx * hits / totalHits);
			return {
				name: a[0],
				cat: catOf(a[0]),
				hits: hits,
				count: hits,
				rx_bytes: rx,
				tx_bytes: tx,
				bytes: rx + tx,
				queue: String(1 + ((idx + j) % 4))
			};
		});
		var domains = seed.domains.map(function(d) { return { name: d[0], count: d[1] }; });
		var count = 0;
		apps.forEach(function(a) { count += a.hits; });
		return {
			mac: seed.mac,
			ip: seed.ip,
			hostname: seed.hostname,
			alias: '',
			count: count,
			seen_ns: (created - idx * 37 - 3) * 1000000000,
			apps: apps,
			domains: domains,
			rx_bytes: seed.hw_rx,
			tx_bytes: seed.hw_tx,
			rx_pkts: Math.round(seed.hw_rx / 800),
			tx_pkts: Math.round(seed.hw_tx / 600),
			rx_pkts_available: true,
			stats_available: true,
			hw_rx: seed.hw_rx,
			hw_tx: seed.hw_tx
		};
	});

	DOMAIN_POOL = [];
	APP_POOL = [];
	devices.forEach(function(dev) {
		dev.domains.forEach(function(d) {
			DOMAIN_POOL.push({ name: d.name, mac: dev.mac });
		});
		dev.apps.forEach(function(a) {
			APP_POOL.push({ name: a.name, mac: dev.mac });
		});
	});

	var records = [];
	var seq = HEAD_SEQ;
	for (var i = 0; i < RECORD_COUNT; i++) {
		var dev = devices[Math.floor(rng() * devices.length) % devices.length];
		var domainEntry = pick(rng, dev.domains);
		var appEntry = pick(rng, dev.apps);
		var engine = pickWeighted(rng);
		var ts = created - i * 11 - Math.floor(rng() * 6);
		var isQuicMeta = (engine === 'quic_meta');
		var isQuicSni = (engine === 'quic');
		var isQuic = isQuicMeta || isQuicSni;
		var isUnknown = (engine === 'unknown');
		/* Every third decrypted-QUIC record simulates a metadata fallback
		 * (no SNI extracted) so the UI's "metadata (not decrypted)" hint is
		 * visible in demo data. */
		var domain = isUnknown ? '' : ((isQuicSni && i % 3 === 0) ? '' : domainEntry.name);
		var bytes = Math.floor(rng() * 64000) + 512;
		records.push({
			seq: String(seq--),
			ts: ts,
			time: formatTime(ts),
			mac: dev.mac,
			ip: dev.ip,
			hostname: dev.hostname,
			app_name: appEntry.name,
			group_name: groupOf(dev),
			domain: domain,
			remote_ip: remoteIpFor(domain, rng),
			remote_port: (engine === 'dns') ? 53 : (engine === 'http' ? 80 : 443),
			proto: (engine === 'dns' || isQuic) ? 'udp' : 'tcp',
			engine: engine,
			action: 1,
			flags: isQuicMeta ? 2 : 0,
			bytes: bytes
		});
	}

	cached = {
		created: created,
		devices: devices,
		records: records,
		head_seq: HEAD_SEQ,
		ring_size: RING_SIZE,
		ring_used: RING_USED,
		dropped: DROPPED
	};
	return cached;
}

function groupOf(dev) {
	var map = {
		'aa:bb:cc:11:22:01': 'Office',
		'aa:bb:cc:11:22:02': 'Social',
		'aa:bb:cc:11:22:03': 'Streaming',
		'aa:bb:cc:11:22:04': 'Streaming',
		'aa:bb:cc:11:22:05': 'Storage',
		'aa:bb:cc:11:22:06': 'Office',
		'aa:bb:cc:11:22:07': 'IoT'
	};
	return map[dev.mac] || 'Default';
}

function remoteIpFor(domain, rng) {
	var table = {
		'api.bilibili.com': '203.107.1.1',
		'weixin.qq.com': '101.91.34.10',
		'www.douyin.com': '111.45.1.20',
		'youtube.com': '142.250.4.100',
		'api.spotify.com': '35.186.224.25',
		'iobserve.com': '13.107.42.12',
		'github.com': '140.82.112.3',
		'iqiyi.com': '220.181.38.148',
		'nflxvideo.net': '45.57.0.10',
		'docker.io': '52.1.184.42',
		'plex.tv': '99.82.128.10',
		'synology.com': '203.107.1.1'
	};
	return table[domain] || ('203.0.113.' + (Math.floor(rng() * 250) + 1));
}

function catOf(name) {
	var map = {
		'微信': '社交通讯', 'QQ': '社交通讯', '哔哩哔哩': '影音流媒', '抖音': '影音流媒',
		'爱奇艺': '影音流媒', 'YouTube': '影音流媒', 'Netflix': '影音流媒', '网易云音乐': '音乐',
		'QQ音乐': '音乐', 'Safari': '浏览', 'Google Chrome': '浏览', 'GitHub': '开发',
		'Visual Studio Code': '开发', 'Docker Hub': '系统', 'Plex': '影音流媒',
		'Microsoft Teams': '办公', 'Outlook': '办公', 'Slack': '办公', 'Zoom': '办公',
		'NAS': '存储', 'Synology Drive': '存储', '小爱同学': 'IoT'
	};
	return map[name] || '应用';
}

function pickWeighted(rng) {
	var total = 0;
	ENGINE_PROFILE.forEach(function(e) { total += e.weight; });
	var roll = rng() * total;
	for (var i = 0; i < ENGINE_PROFILE.length; i++) {
		roll -= ENGINE_PROFILE[i].weight;
		if (roll <= 0)
			return ENGINE_PROFILE[i].engine;
	}
	return 'tls';
}

function status() {
	var d = build();
	return {
		running: true,
		engine: 'kernel_sni+p1',
		available: true,
		hw_offload: true,
		ring: {
			size: d.ring_size,
			used: d.ring_used,
			head_seq: d.head_seq,
			dropped: d.dropped,
			sampled: d.head_seq
		},
		parse: { tls: 9120, http: 4210, dns: 3960, quic_meta: 760, quic_sni: 280, unknown: 122 },
		updated_ns: d.created * 1000000000,
		version: '0.1.0-demo',
		mock: true
	};
}

function devices() {
	return { devices: build().devices };
}

function rank() {
	var d = build();
	var appMap = {};
	var queueMap = {};

	d.devices.forEach(function(dev) {
		dev.apps.forEach(function(a) {
			var key = (a.name || '') + '\u0000' + (a.cat || '');
			if (!appMap[key])
				appMap[key] = { name: a.name, cat: a.cat, hits: 0, bytes: 0, queue: a.queue,
					active_sec: 60 + ((a.hits || 0) % 900) };
			appMap[key].hits += a.hits;
			appMap[key].bytes += a.bytes;
			var q = String(a.queue || '0');
			if (!queueMap[q])
				queueMap[q] = { queue: q, bytes: 0, pkts: 0, flows: 0, topApp: a.name, topBytes: 0 };
			queueMap[q].bytes += a.bytes;
			queueMap[q].pkts += Math.round((a.bytes || 0) / 700);
			queueMap[q].flows += a.hits;
			if (a.bytes > queueMap[q].topBytes) {
				queueMap[q].topBytes = a.bytes;
				queueMap[q].topApp = a.name;
			}
		});
	});

	var apps = Object.keys(appMap).map(function(k) { return appMap[k]; })
		.sort(function(x, y) { return y.bytes - x.bytes; });
	var queues = Object.keys(queueMap).map(function(k) {
		var q = queueMap[k];
		delete q.topBytes;
		return q;
	}).sort(function(x, y) { return Number(x.queue) - Number(y.queue); });

	return {
		source: 'sqm-readonly',
		sqm_enabled: true,
		scope: 'snapshot',
		updated_ns: Date.now() * 1000000,
		available: true,
		top_apps: apps,
		queues: queues,
		mock: true
	};
}

function config() {
	return {
		available: true,
		enabled: true,
		http: true,
		tls: true,
		dns: true,
		quic_meta: true,
		quic: false,
		quic_supported: true,
		mask_mac: false,
		mask_ip: false,
		sample_len: 512,
		poll_ms: 1000,
		ring_size: RING_SIZE,
		dns_dedupe_sec: 60
	};
}

function matches(rec, filter) {
	filter = filter || {};
	if (filter.mac && filter.mac !== 'all' && rec.mac !== filter.mac)
		return false;
	if (filter.engine && filter.engine !== 'all') {
		var wanted = String(filter.engine);
		if (wanted === 'tls' && rec.engine !== 'tls')
			return false;
		if (wanted === 'http' && rec.engine !== 'http')
			return false;
		if (wanted === 'dns' && rec.engine !== 'dns')
			return false;
		if (wanted === 'quic_meta' && rec.engine !== 'quic_meta')
			return false;
		if (wanted === 'quic' && rec.engine !== 'quic')
			return false;
		if (wanted === 'unknown' && rec.engine !== 'unknown')
			return false;
	}
	if (filter.from && Number(rec.ts) < Number(filter.from))
		return false;
	if (filter.to && Number(rec.ts) > Number(filter.to))
		return false;
	if (filter.q) {
		var q = String(filter.q).toLowerCase();
		var blob = [rec.domain, rec.app_name, rec.hostname, rec.ip, rec.mac,
			rec.remote_ip, rec.remote_port, rec.group_name].join(' ').toLowerCase();
		if (blob.indexOf(q) === -1)
			return false;
	}
	return true;
}

function filtered(filter) {
	return build().records.filter(function(rec) { return matches(rec, filter); });
}

function list(opts) {
	opts = opts || {};
	var all = filtered(opts.filter);
	var offset = Math.max(0, Number(opts.offset) || 0);
	var limit = Math.max(1, Math.min(200, Number(opts.limit) || 50));
	var page = all.slice(offset, offset + limit);
	return {
		total: all.length,
		offset: offset,
		limit: limit,
		records: page,
		next_seq: page.length ? page[0].seq : String(HEAD_SEQ),
		has_more: (offset + page.length) < all.length,
		mock: true
	};
}

function csvEscape(value) {
	var s = (value == null) ? '' : String(value);
	if (/^[=+\-@]/.test(s))
		s = "'" + s;
	if (/[",\r\n]/.test(s))
		s = '"' + s.replace(/"/g, '""') + '"';
	return s;
}

function exportCsv(filter) {
	var rows = filtered(filter);
	var header = ['时间', '终端IP', 'MAC', '主机名', '协议', '远端IP:端口', '域名', '引擎', '应用', '分组', '动作', '字节'];
	var lines = [header.map(csvEscape).join(',')];
	rows.forEach(function(rec) {
		lines.push([
			rec.time, rec.ip, rec.mac, rec.hostname, rec.proto,
			rec.remote_ip + ':' + rec.remote_port, rec.domain, rec.engine,
			rec.app_name, rec.group_name,
			rec.action === 2 ? 'drop' : (rec.action === 1 ? 'audit' : 'forward'),
			rec.bytes
		].map(csvEscape).join(','));
	});
	return {
		ok: true,
		mock: true,
		rows: rows.length,
		csv: '\ufeff' + lines.join('\r\n') + '\r\n'
	};
}

return baseclass.extend({
	status: status,
	devices: devices,
	rank: rank,
	config: config,
	list: list,
	exportCsv: exportCsv
});
