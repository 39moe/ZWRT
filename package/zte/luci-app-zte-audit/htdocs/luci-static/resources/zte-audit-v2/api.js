'use strict';
'require baseclass';
'require rpc';
'require uci';
'require fs';
'require zte-audit-v2.format as fmt';
'require zte-audit-v2.mock as mock';

/*
 * RPC adapter + master-switch control for luci-app-zte-audit.
 *
 * Design rules:
 *  - The plugin is DISABLED BY DEFAULT: the page reads the UCI master switch
 *    zte-audit.main.enabled and performs no "zte.audit" RPC at all while it
 *    is off (the daemon may not even be running).
 *  - Enabling persists the UCI switch, runs /etc/init.d/zte-audit start and
 *    then probes the ubus object; disabling stops the service again.
 *  - Read calls never fake success. Demo data is opt-in only (?mock=1 or the
 *    on-page "demo data" action), it is clearly marked and write actions are
 *    rejected while it is active.
 *  - ubus/daemon unavailable is displayed as "not running / not enabled"
 *    by the view, never as a red error.
 */

var RPC_OBJECT = 'zte.audit';

var callUciCommit = rpc.declare({
	object: 'uci',
	method: 'commit',
	params: [ 'config' ],
	reject: true
});

var callStatus = rpc.declare({
	object: RPC_OBJECT,
	method: 'status',
	expect: { '': {} }
});

var callList = rpc.declare({
	object: RPC_OBJECT,
	method: 'list',
	params: [ 'since_seq', 'offset', 'limit', 'filter' ],
	expect: { '': {} }
});

var callDevices = rpc.declare({
	object: RPC_OBJECT,
	method: 'devices',
	expect: { '': {} }
});

var callRankRange = rpc.declare({
	object: RPC_OBJECT,
	method: 'rank',
	params: [ 'from', 'to', 'limit' ],
	expect: { '': {} }
});

var callRankLegacy = rpc.declare({
	object: RPC_OBJECT,
	method: 'rank',
	expect: { '': {} }
});

var callRename = rpc.declare({
	object: RPC_OBJECT,
	method: 'rename',
	params: [ 'mac', 'name' ],
	expect: { '': {} },
	reject: true
});

var callConfigGet = rpc.declare({
	object: RPC_OBJECT,
	method: 'config_get',
	expect: { '': {} }
});

var callConfigSet = rpc.declare({
	object: RPC_OBJECT,
	method: 'config_set',
	params: [ 'json' ],
	expect: { '': {} },
	reject: true
});

var callExport = rpc.declare({
	object: RPC_OBJECT,
	method: 'export',
	params: [ 'since_seq', 'filter' ],
	expect: { '': {} },
	reject: true
});

var callClear = rpc.declare({
	object: RPC_OBJECT,
	method: 'clear',
	expect: { '': {} },
	reject: true
});

var RANGE_OPTIONS = [
	{ id: 'all', label: 'zte-audit.logs.all_ranges' },
	{ id: '15m', label: 'zte-audit.logs.range_15m' },
	{ id: '1h', label: 'zte-audit.logs.range_1h' },
	{ id: '6h', label: 'zte-audit.logs.range_6h' },
	{ id: 'today', label: 'zte-audit.logs.range_today' }
];

var REFRESH_OPTIONS = [
	{ value: 5000, label: 'zte-audit.settings.refresh.5s' },
	{ value: 10000, label: 'zte-audit.settings.refresh.10s' },
	{ value: 30000, label: 'zte-audit.settings.refresh.30s' },
	{ value: 0, label: 'zte-audit.settings.refresh.manual' }
];

var PAGE_SIZES = [ 50, 100, 200 ];
var LIMIT_MAX = 200;

var state = {
	mode: null,          /* null | "live" | "mock" | "down" */
	demoForced: false,   /* ?mock=1 */
	demoUser: false,     /* user clicked "demo data" on the page */
	lastError: null,
	lastStatus: null
};

/* ---------------------------------------------------------------- helpers */

function queryFlag(name) {
	try {
		var search = (typeof window !== 'undefined' && window.location) ? String(window.location.search || '') : '';
		var hash = (typeof window !== 'undefined' && window.location) ? String(window.location.hash || '') : '';
		var re = new RegExp('[?&]' + name + '=([^&]*)');
		var m = re.exec(search);
		if (m)
			return decodeURIComponent(m[1]);
		if (hash.indexOf(name) !== -1)
			return '1';
	} catch (e) {}
	return null;
}

state.demoForced = (function() {
	var v = queryFlag('mock');
	return (v === '1' || v === 'true' || v === 'yes');
})();

/* ?nomock=1 is still accepted for backwards compatibility; demo data is opt-in
 * since the master switch was introduced, so no extra handling is required. */

function int(value, dflt) {
	if (value === null || value === undefined || value === '')
		return (dflt === undefined) ? 0 : dflt;
	var n = Number(value);
	if (!isFinite(n))
		return (dflt === undefined) ? 0 : dflt;
	return Math.round(n);
}

function num(value, dflt) {
	if (value === null || value === undefined || value === '')
		return (dflt === undefined) ? null : dflt;
	var n = Number(value);
	return isFinite(n) ? n : (dflt === undefined ? null : dflt);
}

function firstString() {
	for (var i = 0; i < arguments.length; i++) {
		var v = arguments[i];
		if (v !== null && v !== undefined && String(v).trim() !== '')
			return String(v).trim();
	}
	return '';
}

function toBool(value, dflt) {
	if (value === true || value === 1)
		return true;
	if (value === false || value === 0)
		return false;
	if (typeof value === 'string') {
		var s = value.trim().toLowerCase();
		if (s === '1' || s === 'true' || s === 'yes' || s === 'on' || s === 'enabled')
			return true;
		if (s === '0' || s === 'false' || s === 'no' || s === 'off' || s === 'disabled')
			return false;
	}
	return (dflt === undefined) ? false : !!dflt;
}

function serviceError() {
	var err = new Error(fmt.T('zte-audit.status.service_down'));
	err.code = 'SERVICE_DOWN';
	return err;
}

function nowSec() {
	return Math.floor(Date.now() / 1000);
}

function hex2(n) {
	var s = (Number(n) || 0).toString(16);
	return s.length < 2 ? '0' + s : s;
}

function macText(value) {
	if (!value)
		return '';
	if (typeof value === 'string')
		return value.trim().toLowerCase();
	if (Array.isArray(value) && value.length >= 6) {
		var out = [];
		for (var i = 0; i < 6; i++)
			out.push(hex2(value[i]));
		return out.join(':');
	}
	return '';
}

function protoText(value) {
	if (value === null || value === undefined)
		return '';
	var s = String(value).trim().toLowerCase();
	if (s === '6' || s === 'tcp')
		return 'tcp';
	if (s === '17' || s === 'udp')
		return 'udp';
	if (s === '1' || s === 'icmp')
		return 'icmp';
	return s;
}

function shortTime(text) {
	var s = String(text || '').trim();
	var m = /^\d{4}-\d{2}-\d{2}[ T](\d{2}:\d{2}(?::\d{2})?)/.exec(s);
	if (m)
		return m[1];
	if (/^\d{2}:\d{2}(:\d{2})?$/.test(s))
		return s;
	return s;
}

function normalizePairs(list) {
	var out = [];
	if (!Array.isArray(list))
		return out;
	list.forEach(function(item) {
		if (item === null || item === undefined)
			return;
		if (typeof item === 'string' || typeof item === 'number') {
			var nameOnly = String(item).trim();
			if (nameOnly)
				out.push({ name: nameOnly, count: 0 });
			return;
		}
		var name = firstString(item.name, item.app, item.app_name, item.domain,
			item.sni, item.host, item.label, item.title);
		var count = int(item.count !== undefined ? item.count : (item.records !== undefined ? item.records : item.hits), 0);
		if (name)
			out.push({ name: name, count: count });
	});
	out.sort(function(a, b) { return b.count - a.count; });
	return out;
}

/* ------------------------------------------------------------ normalizers */

/*
 * Engine breakdown. Old daemons only report parse.quic (QUIC metadata);
 * W22 adds QUIC Initial SNI decryption counters under parse.quic_sni (or
 * quic_decrypt/quic_hits). Keep both concepts distinct while remaining
 * backward compatible: without an explicit SNI counter, parse.quic is
 * treated as metadata exactly like before.
 */
function buildParse(parseRaw, raw) {
	parseRaw = parseRaw || {};
	var sniRaw;
	if (parseRaw.quic_sni !== undefined)
		sniRaw = parseRaw.quic_sni;
	else if (parseRaw.quic_decrypt !== undefined)
		sniRaw = parseRaw.quic_decrypt;
	else if (parseRaw.quic_decrypted !== undefined)
		sniRaw = parseRaw.quic_decrypted;
	else if (parseRaw.quic_hits !== undefined)
		sniRaw = parseRaw.quic_hits;
	else if (raw && raw.quic_sni !== undefined)
		sniRaw = raw.quic_sni;
	var hasSni = (sniRaw !== undefined && sniRaw !== null);
	var metaRaw;
	if (parseRaw.quic_meta !== undefined)
		metaRaw = parseRaw.quic_meta;
	else if (parseRaw.quic_undec !== undefined)
		metaRaw = parseRaw.quic_undec;
	else if (parseRaw.quic_metadata !== undefined)
		metaRaw = parseRaw.quic_metadata;
	else if (parseRaw.quic_undecrypted !== undefined)
		metaRaw = parseRaw.quic_undecrypted;
	else
		metaRaw = parseRaw.quic;
	return {
		http: int(parseRaw.http, 0),
		tls: int(parseRaw.tls !== undefined ? parseRaw.tls : parseRaw.sni, 0),
		dns: int(parseRaw.dns, 0),
		quic_meta: int(metaRaw, 0),
		quic_sni: hasSni ? int(sniRaw, 0) : null,
		unknown: int(parseRaw.unknown !== undefined ? parseRaw.unknown : parseRaw.none, 0)
	};
}

function normalizeStatus(raw) {
	raw = raw || {};
	var engineRaw = raw.engine;
	var engineStr = (typeof engineRaw === 'string') ? engineRaw.trim().toLowerCase() : '';
	var engineObj = (engineRaw && typeof engineRaw === 'object') ? engineRaw : {};

	var running = toBool(raw.running, false);
	var engineEnabled = running && engineStr !== 'disabled' && engineObj.enabled !== false;

	var accel = engineObj.accel_mode ? String(engineObj.accel_mode).toLowerCase()
		: (toBool(raw.hw_offload, false) ? 'hw' : (running ? 'sw' : 'off'));
	if (accel !== 'hw' && accel !== 'sw')
		accel = toBool(raw.hw_offload, false) ? 'hw' : (running ? 'sw' : 'off');

	var parseRaw = (raw.parse && typeof raw.parse === 'object') ? raw.parse : (engineObj.parse || {});
	var ringRaw = (raw.ring && typeof raw.ring === 'object') ? raw.ring : {};
	var ringSize = int(ringRaw.size !== undefined ? ringRaw.size : ringRaw.capacity, 0);
	var ringUsed = int(ringRaw.used, 0);
	var headSeq = int(ringRaw.head_seq, 0);
	var sampled = int(ringRaw.sampled !== undefined ? ringRaw.sampled : headSeq, 0);
	var pct = ringSize > 0 ? Math.min(100, Math.round(ringUsed * 1000 / ringSize) / 10) : 0;

	var st = {
		mock: !!raw.mock,
		running: running,
		engine: {
			enabled: engineEnabled,
			mode: engineStr || '',
			accel: accel,
			available: (raw.available === undefined) ? true : toBool(raw.available, true),
			source: firstString(engineObj.source_text, raw.source_text),
			degrade_reason: firstString(engineObj.degrade_reason, raw.degrade_reason),
			parse: buildParse(parseRaw, raw)
		},
		ring: {
			size: ringSize,
			used: ringUsed,
			head_seq: headSeq,
			dropped: int(ringRaw.dropped, 0),
			sampled: sampled,
			pct: pct
		},
		updated_ns: num(raw.updated_ns, null),
		coverage: (raw.coverage && typeof raw.coverage === 'object') ? {
			sampled: num(raw.coverage.sampled, 0),
			with_domain: num(raw.coverage.with_domain, 0)
		} : null,
		quic_sampler: (raw.quic_sampler && typeof raw.quic_sampler === 'object') ? {
			samples: num(raw.quic_sampler.samples, 0),
			decoded: num(raw.quic_sampler.decoded, 0),
			failed: num(raw.quic_sampler.failed, 0)
		} : null,
		version: firstString(raw.version, raw.daemon_version),
		persist: (raw.persist && typeof raw.persist === 'object') ? {
			enabled: toBool(raw.persist.enabled, false),
			retain_days: int(raw.persist.retain_days, 0),
			max_mb: int(raw.persist.max_mb, 0),
			records: num(raw.persist.records, 0),
			files: int(raw.persist.files, 0),
			bytes: num(raw.persist.bytes, 0),
			dropped: num(raw.persist.dropped, 0),
			errors: num(raw.persist.errors, 0),
			last_error: firstString(raw.persist.last_error),
			dir: firstString(raw.persist.dir)
		} : null
	};
	return st;
}

function normalizeConfig(raw) {
	raw = raw || {};
	var cfg = raw;
	if (raw.config && typeof raw.config === 'object')
		cfg = raw.config;
	else if (raw.json && typeof raw.json === 'object')
		cfg = raw.json;

	var known = [ 'enabled', 'http', 'tls', 'dns', 'quic_meta', 'mask_mac', 'mask_ip',
		'persist', 'retain_days', 'max_mb',
		'sample_len', 'poll_ms', 'ring_size', 'dns_dedupe_sec' ];
	var seen = 0;
	known.forEach(function(k) { if (cfg[k] !== undefined) seen++; });

	var available = (raw.available !== undefined) ? toBool(raw.available, false) : (seen > 0);
	/* W22 adds an experimental QUIC SNI decryption field `quic`. Older
	 * daemons do not expose it; the UI then hides the switch and explains. */
	var quicSupported = (cfg.quic !== undefined) || (raw.quic_supported !== undefined && toBool(raw.quic_supported, false));
	return {
		available: available,
		enabled: toBool(cfg.enabled, false),
		http: toBool(cfg.http, true),
		tls: toBool(cfg.tls, true),
		dns: toBool(cfg.dns, true),
		quic_meta: toBool(cfg.quic_meta, true),
		quic: toBool(cfg.quic, false),
		quic_supported: quicSupported,
		mask_mac: toBool(cfg.mask_mac, false),
		mask_ip: toBool(cfg.mask_ip, false),
		persist: toBool(cfg.persist, false),
		retain_days: int(cfg.retain_days, 3),
		max_mb: int(cfg.max_mb, 16),
		sample_len: int(cfg.sample_len, 512),
		poll_ms: int(cfg.poll_ms, 1000),
		ring_size: int(cfg.ring_size, 4096),
		dns_dedupe_sec: int(cfg.dns_dedupe_sec, 60),
		mock: !!raw.mock
	};
}

function normalizeRecord(raw) {
	raw = raw || {};
	var ts = num(raw.ts, 0) || 0;
	var tsNs = num(raw.ts_ns !== undefined ? raw.ts_ns : raw.time_ns, null);
	/* zte.auditd reports ts_ns as wall-clock nanoseconds (epoch based). Derive
	 * seconds only when the value is clearly wall-clock, so a monotonic
	 * fallback value is never mistaken for a Unix timestamp. */
	if (!ts && tsNs !== null && tsNs > 1e15)
		ts = Math.floor(tsNs / 1e9);
	var timeText = '';
	var timeTitle = '';

	if (typeof raw.time === 'string' && raw.time.trim() !== '') {
		timeText = shortTime(raw.time);
		timeTitle = raw.time.trim();
	}
	if (!timeText && ts > 0) {
		timeText = fmt.fmtClockSec(ts);
		timeTitle = fmt.fmtTimestamp(ts);
	}
	if (!timeText)
		timeText = '—';

	var domain = firstString(raw.domain, raw.sni, raw.host);
	if (domain === '-')
		domain = '';

	var remote = firstString(raw.remote);
	if (!remote) {
		var remoteIp = firstString(raw.remote_ip, raw.daddr);
		var remotePort = int(raw.remote_port !== undefined ? raw.remote_port : raw.dport, 0);
		if (remoteIp)
			remote = remoteIp + (remotePort > 0 ? ':' + remotePort : '');
	}

	var flagsRaw = int(raw.flags, 0);
	var familyNum = int(raw.family, 0);
	var familyStr = String((raw.family === null || raw.family === undefined) ? '' : raw.family).toLowerCase();
	var flags = {
		hw: (raw.hw_offload !== undefined) ? toBool(raw.hw_offload) : ((flagsRaw & 1) !== 0),
		ipv6: (raw.ipv6_mapped !== undefined) ? toBool(raw.ipv6_mapped) : (((flagsRaw & 2) !== 0) || familyNum === 6 || familyStr === 'ipv6'),
		dnsDedupe: (raw.dns_dedupe !== undefined) ? toBool(raw.dns_dedupe) : ((flagsRaw & 4) !== 0)
	};

	var groupId = int(raw.group_id, 0);
	var groupName = firstString(raw.group_name, raw.group);
	if (!groupName && groupId > 0)
		groupName = 'G' + groupId;

	return {
		seq: (raw.seq === null || raw.seq === undefined) ? '' : String(raw.seq),
		ts: ts,
		ts_ns: tsNs,
		timeText: timeText,
		timeTitle: timeTitle || timeText,
		ageSec: null,
		mac: macText(raw.mac),
		ip: firstString(raw.ip, raw.src_ip, raw.client_ip),
		hostname: firstString(raw.hostname, raw.dhcp_tag, raw.host_name),
		alias: firstString(raw.alias),
		appName: firstString(raw.app_name, raw.cat_name, raw.app),
		appId: int(raw.app_id, 0),
		catName: firstString(raw.cat_name),
		groupName: groupName,
		groupId: groupId,
		domain: domain,
		remote: remote,
		proto: protoText(raw.proto),
		family: familyStr || String(familyNum || ''),
		engineId: fmt.normalizeEngineId(raw.engine),
		actionId: fmt.normalizeActionId(raw.action),
		truncated: toBool(raw.truncated, false),
		bytes: int(raw.bytes, 0),
		flags: flags,
		raw: raw
	};
}

function normalizeList(raw) {
	raw = raw || {};
	var items = [];
	if (Array.isArray(raw.records))
		items = raw.records;
	else if (Array.isArray(raw.items))
		items = raw.items;
	else if (Array.isArray(raw))
		items = raw;

	var records = items.map(normalizeRecord);
	var total = (raw.total !== undefined && raw.total !== null) ? int(raw.total, records.length) : records.length;
	return {
		total: total,
		records: records,
		next_seq: (raw.next_seq === null || raw.next_seq === undefined) ? '' : String(raw.next_seq),
		has_more: !!raw.has_more,
		mock: !!raw.mock
	};
}

function normalizeDevApps(list) {
	var out = [];
	if (!Array.isArray(list))
		return out;
	list.forEach(function(item) {
		if (item === null || item === undefined)
			return;
		var a = (typeof item === 'string' || typeof item === 'number')
			? { name: String(item) } : item;
		var name = firstString(a.name, a.app_name, a.app, a.label, a.title);
		var appId = int(a.app_id, 0);
		var tx = num(a.tx_bytes, null);
		var rx = num(a.rx_bytes, null);
		var bytes = num(a.bytes, null);
		if (bytes === null && (rx !== null || tx !== null))
			bytes = (rx || 0) + (tx || 0);
		var hits = int(a.hits !== undefined ? a.hits : (a.count !== undefined ? a.count : a.audit_count), 0);
		out.push({
			name: name || (appId > 0 ? ('App #' + appId) : ''),
			cat: firstString(a.cat, a.cat_name, a.category, a.group),
			hits: hits,
			count: hits,
			bytes: bytes || 0,
			queue: (a.queue !== undefined && a.queue !== null && a.queue !== '') ? String(a.queue) : '',
			appId: appId
		});
	});
	return out.filter(function(a) { return !!a.name; })
		.sort(function(a, b) { return (b.bytes - a.bytes) || (b.hits - a.hits); });
}

function normalizeDevDomains(list) {
	var out = [];
	if (!Array.isArray(list))
		return out;
	list.forEach(function(item) {
		var d = (typeof item === 'string' || typeof item === 'number') ? { name: String(item) } : (item || {});
		var name = firstString(d.name, d.domain, d.sni, d.host);
		var count = int(d.count !== undefined ? d.count : d.hits, 0);
		if (name)
			out.push({ name: name, count: count });
	});
	out.sort(function(a, b) { return b.count - a.count; });
	return out;
}

function normalizeRankApp(item) {
	var a = item || {};
	return {
		name: firstString(a.name, a.app_name, a.app, a.label),
		cat: firstString(a.cat, a.cat_name, a.category, a.group),
		bytes: num(a.bytes !== undefined ? a.bytes : ((num(a.rx_bytes, 0) || 0) + (num(a.tx_bytes, 0) || 0)), 0) || 0,
		hits: int(a.hits !== undefined ? a.hits : a.count, 0),
		queue: (a.queue !== undefined && a.queue !== null && a.queue !== '') ? String(a.queue) : '',
		appId: int(a.app_id, 0),
		device: firstString(a.device, a.mac, a.host),
		pct: num(a.pct, null),
		activeSec: num(a.active_sec !== undefined ? a.active_sec : a.activeSec, null),
		lastSeen: num(a.last_seen, null)
	};
}

function normalizeRankQueue(item) {
	var q = item || {};
	return {
		queue: firstString(q.queue, q.qid, q.name, q.id),
		bytes: num(q.bytes, 0) || 0,
		pkts: num(q.pkts, 0) || 0,
		flows: num(q.flows, 0) || 0,
		topApp: firstString(q.top_app, q.topApp, q.app, q.hint),
		device: firstString(q.device, q.mac)
	};
}

function normalizeRank(raw) {
	var src = (raw && typeof raw === 'object' && !Array.isArray(raw)) ? raw : {};
	var appsRaw = [];
	var queuesRaw = [];
	var inner = (src.rank && typeof src.rank === 'object' && !Array.isArray(src.rank)) ? src.rank : null;
	if (Array.isArray(src))
		appsRaw = src;
	else if (inner) {
		appsRaw = inner.top_apps || inner.apps || inner.items || [];
		queuesRaw = inner.queues || inner.pol2 || inner.qos || [];
	}
	else {
		appsRaw = src.top_apps || src.apps || src.rank_apps || [];
		queuesRaw = src.queues || src.pol2 || src.qos || src.queue_rank || [];
	}
	var apps = (Array.isArray(appsRaw) ? appsRaw : []).map(normalizeRankApp)
		.filter(function(a) { return !!a.name; })
		.sort(function(a, b) { return b.bytes - a.bytes; });
	var queues = (Array.isArray(queuesRaw) ? queuesRaw : []).map(normalizeRankQueue)
		.filter(function(q) { return q.queue !== '' || q.bytes > 0 || q.pkts > 0; });
	var sqmEnabled = (src.sqm_enabled === undefined || src.sqm_enabled === null)
		? null : toBool(src.sqm_enabled);
	var available = (src.available !== undefined) ? toBool(src.available, true)
		: (apps.length > 0 || queues.length > 0 || sqmEnabled !== null);
	return {
		available: available,
		degraded: !available || (apps.length === 0 && queues.length === 0),
		source: firstString(src.source, src.stats_source, src.data_source),
		sqmEnabled: sqmEnabled,
		scope: firstString(src.scope, src.mode, src.window, src.period, src.period_mode, src.counter_mode),
		from: num(src.from, null),
		to: num(src.to, null),
		limit: num(src.limit, null),
		updated_ns: num(src.updated_ns, null),
		since_ns: num(src.since_ns, null),
		apps: apps,
		queues: queues,
		error: firstString(src.error, src.reason),
		raw: src
	};
}

function normalizeDevice(raw) {
	raw = raw || {};
	return {
		mac: macText(raw.mac),
		ip: firstString(raw.ip, raw.last_ip, raw.addr),
		hostname: firstString(raw.hostname, raw.dhcp_tag, raw.host),
		alias: firstString(raw.alias, raw.name),
		count: int(raw.count !== undefined ? raw.count : raw.audit_count, 0),
		seen_ns: num(raw.seen_ns, null),
		last_seen: int(raw.last_seen, 0),
		apps: normalizeDevApps(raw.apps !== undefined ? raw.apps : raw.top_apps),
		domains: normalizeDevDomains(raw.domains !== undefined ? raw.domains : raw.top_domains),
		rx_bytes: num(raw.rx_bytes !== undefined ? raw.rx_bytes : raw.hw_rx, 0) || 0,
		tx_bytes: num(raw.tx_bytes !== undefined ? raw.tx_bytes : raw.hw_tx, 0) || 0,
		rx_pkts: num(raw.rx_pkts, 0) || 0,
		tx_pkts: num(raw.tx_pkts, 0) || 0,
		stats_available: raw.stats_available !== undefined ? toBool(raw.stats_available, true) : null,
		hw_rx: num(raw.hw_rx !== undefined ? raw.hw_rx : raw.rx_bytes, 0) || 0,
		hw_tx: num(raw.hw_tx !== undefined ? raw.hw_tx : raw.tx_bytes, 0) || 0,
		ageSec: null,
		label: '',
		raw: raw
	};
}

function normalizeDevices(raw) {
	var list = [];
	if (Array.isArray(raw))
		list = raw;
	else if (raw && Array.isArray(raw.devices))
		list = raw.devices;
	else if (raw && Array.isArray(raw.items))
		list = raw.items;

	var out = [];
	var byMac = {};
	list.forEach(function(item) {
		var dev = normalizeDevice(item);
		if (!dev.mac && !dev.ip)
			return;
		var key = dev.mac || dev.ip;
		var prev = byMac[key];
		if (prev) {
			prev.count += dev.count;
			prev.hw_rx += dev.hw_rx;
			prev.hw_tx += dev.hw_tx;
			prev.rx_bytes += dev.rx_bytes;
			prev.tx_bytes += dev.tx_bytes;
			prev.rx_pkts += dev.rx_pkts;
			prev.tx_pkts += dev.tx_pkts;
			prev.apps = normalizeDevApps(prev.apps.concat(dev.apps));
			prev.domains = normalizeDevDomains(prev.domains.concat(dev.domains));
			if (dev.hostname)
				prev.hostname = dev.hostname;
			if (dev.alias)
				prev.alias = dev.alias;
			if (dev.ip)
				prev.ip = dev.ip;
			return;
		}
		byMac[key] = dev;
		out.push(dev);
	});

	out.sort(function(a, b) { return (b.count - a.count) || (b.hw_rx + b.hw_tx) - (a.hw_rx + a.hw_tx); });
	return out;
}

/* Attach relative ages and display labels using one shared status snapshot. */
function decorateDevices(list, status) {
	var updatedNs = status ? status.updated_ns : null;
	(list || []).forEach(function(dev) {
		dev.ageSec = null;
		if (dev.seen_ns !== null) {
			var seenNs = dev.seen_ns;
			if (seenNs > 1e15) {
				/* zte.auditd exposes wall-clock nanoseconds. */
				var wallAge = nowSec() - Math.floor(seenNs / 1e9);
				if (wallAge >= -60 && wallAge < 90 * 86400)
					dev.ageSec = wallAge;
			}
			else if (updatedNs !== null) {
				var diff = (updatedNs - seenNs) / 1e9;
				if (isFinite(diff) && diff >= -60 && diff < 90 * 86400)
					dev.ageSec = diff;
			}
		}
		else if (dev.last_seen > 0) {
			var lastAge = nowSec() - dev.last_seen;
			if (lastAge >= -60 && lastAge < 90 * 86400)
				dev.ageSec = lastAge;
		}
		dev.label = dev.alias || dev.hostname || dev.ip || dev.mac || fmt.T('zte-audit.devices.unknown');
	});
	return list;
}

function decorateRecords(list, status) {
	var updatedNs = status ? status.updated_ns : null;
	(list || []).forEach(function(rec) {
		rec.ageSec = null;
		if (rec.ts > 0) {
			var age = nowSec() - rec.ts;
			if (age >= -60 && age < 90 * 86400)
				rec.ageSec = age;
		}
		else if (rec.ts_ns !== null && updatedNs !== null) {
			var diff = (updatedNs - rec.ts_ns) / 1e9;
			if (isFinite(diff) && diff >= -60 && diff < 90 * 86400)
				rec.ageSec = diff;
		}
	});
	return list;
}

/* --------------------------------------------------------------- filters */

function buildFilter(filters) {
	filters = filters || {};
	var out = {};
	var q = (filters.q === null || filters.q === undefined) ? '' : String(filters.q).trim();
	if (q)
		out.q = q;
	if (filters.mac && filters.mac !== 'all')
		out.mac = String(filters.mac);
	if (filters.engine && filters.engine !== 'all')
		out.engine = String(filters.engine);

	var range = filters.range || 'all';
	if (range !== 'all') {
		var end = nowSec();
		var from = 0;
		if (range === 'today') {
			var d = new Date();
			d.setHours(0, 0, 0, 0);
			from = Math.floor(d.getTime() / 1000);
		}
		else {
			var seconds = { '15m': 900, '1h': 3600, '6h': 21600 }[range] || 0;
			if (seconds > 0)
				from = end - seconds;
		}
		if (from > 0) {
			out.from = from;
			out.to = end;
		}
	}
	return out;
}

/* ------------------------------------------------------------ local prefs */

function storageGet(key) {
	try {
		if (typeof window !== 'undefined' && window.localStorage)
			return window.localStorage.getItem(key);
	} catch (e) {}
	return null;
}

function storageSet(key, value) {
	try {
		if (typeof window !== 'undefined' && window.localStorage)
			window.localStorage.setItem(key, String(value));
	} catch (e) {}
}

function getRefreshMs() {
	var raw = storageGet('zaudit.refresh_ms');
	var value = (raw === null) ? 5000 : int(raw, 5000);
	for (var i = 0; i < REFRESH_OPTIONS.length; i++)
		if (REFRESH_OPTIONS[i].value === value)
			return value;
	return 5000;
}

function setRefreshMs(value) {
	var ms = int(value, 5000);
	var allowed = false;
	for (var i = 0; i < REFRESH_OPTIONS.length; i++)
		if (REFRESH_OPTIONS[i].value === ms)
			allowed = true;
	if (!allowed)
		ms = 5000;
	storageSet('zaudit.refresh_ms', ms);
	return ms;
}

function getPaused() {
	return storageGet('zaudit.paused') === '1';
}

function setPaused(value) {
	storageSet('zaudit.paused', value ? '1' : '0');
}

/*
 * Local alias mirror. P1 zte.auditd persists rename names and exposes them on
 * audit records ("alias"), but the devices RPC does not report a name yet, so
 * the page caches the last rename locally to keep the device list stable.
 */
function aliasKey(mac) {
	return 'zaudit.alias.' + String(mac || '').toLowerCase();
}

function getAlias(mac) {
	if (!mac)
		return '';
	return storageGet(aliasKey(mac)) || '';
}

function setAlias(mac, name) {
	if (!mac)
		return;
	if (name) {
		storageSet(aliasKey(mac), name);
		return;
	}
	try {
		if (typeof window !== 'undefined' && window.localStorage)
			window.localStorage.removeItem(aliasKey(mac));
	} catch (e) {}
}

function applyAliases(list) {
	(list || []).forEach(function(dev) {
		if (dev && dev.mac && !dev.alias)
			dev.alias = getAlias(dev.mac);
	});
	return list;
}

/* ------------------------------------------------------------ read methods */

function isMocking() {
	return !!(state.demoForced || state.demoUser);
}

function isDemoForced() {
	return state.demoForced;
}

function enableDemo() {
	state.demoUser = true;
	state.mode = null;
	state.lastError = null;
}

function stopDemo() {
	state.demoUser = false;
	state.demoForced = false;
	state.mode = null;
	state.lastError = null;
}

function probeStatus() {
	state.mode = null;
	state.lastError = null;
	return status();
}

function status() {
	if (state.demoForced || state.demoUser) {
		state.mode = 'mock';
		return Promise.resolve(normalizeStatus(mock.status()));
	}
	if (state.mode === 'down')
		return Promise.reject(serviceError());

	return callStatus().then(function(raw) {
		state.mode = 'live';
		state.lastError = null;
		var st = normalizeStatus(raw);
		state.lastStatus = st;
		return st;
	}).catch(function(err) {
		state.mode = 'down';
		state.lastError = err;
		throw err;
	});
}

function devices() {
	if (state.demoForced || state.demoUser) {
		state.mode = 'mock';
		return Promise.resolve(normalizeDevices(mock.devices()));
	}
	if (state.mode === 'down')
		return Promise.reject(serviceError());

	return callDevices().then(function(raw) {
		state.mode = 'live';
		return normalizeDevices(raw);
	}).catch(function(err) {
		/* Statistics are advisory: a devices failure must not mark the whole
		 * service down or stop the audit log from working. */
		state.lastError = state.lastError || err;
		throw err;
	});
}

function rankRangeDefaults() {
	var now = Math.floor(Date.now() / 1000);
	var d = new Date();
	d.setHours(0, 0, 0, 0);
	return { from: Math.floor(d.getTime() / 1000), to: now, limit: 20 };
}

function isRankParamRejection(err) {
	var msg = String((err && (err.message || err)) || '').toLowerCase();
	return /invalid|unknown|not found|missing|illegal|param|argument|signature|unsupported/.test(msg);
}

/*
 * Rank supports an explicit [from,to] time range (epoch seconds) plus limit.
 * Older daemons without the from/to signature are handled by retrying the
 * legacy zero-argument call and flagging legacy=true so the UI can fall back
 * to the default statistics with an explanatory hint.
 */
function rank(opts) {
	opts = opts || {};
	var q = rankRangeDefaults();
	var from = (opts.from !== undefined && opts.from !== null) ? int(opts.from, q.from) : q.from;
	var to = (opts.to !== undefined && opts.to !== null) ? int(opts.to, q.to) : q.to;
	var limit = Math.max(1, Math.min(100, int(opts.limit, q.limit)));
	if (from < 0) from = 0;
	if (to <= 0) to = Math.floor(Date.now() / 1000);
	if (from > to) { var tmp = from; from = to; to = tmp; }

	if (state.demoForced || state.demoUser) {
		state.mode = 'mock';
		var demo = normalizeRank(mock.rank());
		demo.from = from; demo.to = to; demo.limit = limit; demo.legacy = false;
		return Promise.resolve(demo);
	}
	if (state.mode === 'down')
		return Promise.resolve(normalizeRank({ available: false, error: 'service not running', from: from, to: to, limit: limit }));

	return callRankRange(from, to, limit).then(function(raw) {
		state.mode = 'live';
		var out = normalizeRank(raw);
		out.from = (out.from === null) ? from : out.from;
		out.to = (out.to === null) ? to : out.to;
		out.limit = (out.limit === null) ? limit : out.limit;
		out.legacy = false;
		return out;
	}).catch(function(err) {
		if (!isRankParamRejection(err))
			return normalizeRank({ available: false, error: firstString(err && err.message, err),
				from: from, to: to, limit: limit });
		/* Legacy daemon: retry without range parameters. */
		return callRankLegacy().then(function(raw) {
			state.mode = 'live';
			var out = normalizeRank(raw);
			out.from = from; out.to = to; out.limit = limit;
			out.legacy = true;
			return out;
		}).catch(function(err2) {
			return normalizeRank({ available: false, error: firstString(err2 && err2.message, err2),
				from: from, to: to, limit: limit });
		});
	});
}

function rankDefaultQuery() {
	return rankRangeDefaults();
}

function renameDevice(mac, name) {
	if (state.demoForced || state.demoUser)
		return Promise.reject(new Error('demo mode is read-only'));
	var blocked = requireLive();
	if (blocked)
		return blocked;
	return callRename(mac, name).then(assertOk);
}

function list(opts) {
	opts = opts || {};
	opts.offset = Math.max(0, int(opts.offset, 0));
	opts.limit = Math.max(1, Math.min(LIMIT_MAX, int(opts.limit, 50)));

	if (state.demoForced || state.demoUser) {
		state.mode = 'mock';
		return Promise.resolve(normalizeList(mock.list(opts)));
	}
	if (state.mode === 'down')
		return Promise.reject(serviceError());

	return callList(opts.since_seq, opts.offset, opts.limit, opts.filter).then(function(raw) {
		state.mode = 'live';
		return normalizeList(raw);
	}).catch(function(err) {
		state.mode = 'down';
		state.lastError = err;
		throw err;
	});
}

function configGet() {
	if (state.demoForced || state.demoUser) {
		state.mode = 'mock';
		return Promise.resolve(normalizeConfig(mock.config()));
	}
	if (state.mode === 'down')
		return Promise.reject(serviceError());

	return callConfigGet().then(function(raw) {
		state.mode = 'live';
		return normalizeConfig(raw);
	}).catch(function(err) {
		state.mode = 'down';
		state.lastError = err;
		throw err;
	});
}

function exportCsv(filter) {
	if (state.demoForced || state.demoUser) {
		state.mode = 'mock';
		return Promise.resolve(mock.exportCsv(filter));
	}
	if (state.mode === 'down')
		return Promise.reject(serviceError());

	return callExport(0, filter).then(function(res) {
		if (res && res.ok === false)
			throw new Error(firstString(res.error, res.message, 'export failed'));
		return res;
	});
}

/* ------------------------------------------------- master switch (UCI) */

function readMaster() {
	return uci.load('zte-audit').then(function() {
		var section = uci.get('zte-audit', 'main');
		var value = uci.get('zte-audit', 'main', 'enabled');
		return {
			known: !!(section || (value !== null && value !== undefined)),
			enabled: (typeof uci.get_bool === 'function')
				? uci.get_bool('zte-audit', 'main', 'enabled')
				: toBool(value, false),
			raw: (value === null || value === undefined) ? '' : String(value)
		};
	}).catch(function(err) {
		return { known: false, enabled: false, error: err, raw: '' };
	});
}

/*
 * Detect whether the SQM flow-control plugin (luci-app-zte-sqm) is enabled.
 * The audit page only reuses SQM for application names / device profiles, so
 * this is an advisory state only: failure to read it is treated as "unknown"
 * (the audit log must never be blocked by SQM).
 */
function readSqm() {
	return uci.load('sqm-npu').then(function() {
		var section = uci.get('sqm-npu', 'wan');
		var value = uci.get('sqm-npu', 'wan', 'enabled');
		return {
			known: !!(section || (value !== null && value !== undefined)),
			enabled: (typeof uci.get_bool === 'function')
				? uci.get_bool('sqm-npu', 'wan', 'enabled')
				: toBool(value, false),
			raw: (value === null || value === undefined) ? '' : String(value)
		};
	}).catch(function(err) {
		return { known: false, enabled: null, error: err, raw: '' };
	});
}

/*
 * Persist zte-audit.main.enabled through the standard LuCI UCI stack
 * (uci.set -> uci.save -> ubus "uci commit"), which is exactly the
 * "uci set zte-audit.main.enabled=...; uci commit zte-audit" sequence.
 */
function persistEnabled(on) {
	return uci.load('zte-audit').then(function() {
		if (!uci.get('zte-audit', 'main') && typeof uci.add === 'function')
			uci.add('zte-audit', 'audit', 'main');
		uci.set('zte-audit', 'main', 'enabled', on ? '1' : '0');
		return uci.save();
	}).then(function() {
		return callUciCommit('zte-audit');
	});
}

function execInit(action) {
	return fs.exec('/etc/init.d/zte-audit', [ action ]).then(function(res) {
		if (res && res.code !== undefined && res.code !== null && Number(res.code) !== 0) {
			var msg = firstString(res.stderr, res.stdout) ||
				('/etc/init.d/zte-audit ' + action + ' exited with code ' + res.code);
			throw new Error(msg);
		}
		return res || { code: 0 };
	});
}

function startService() {
	return execInit('start');
}

function stopService() {
	return execInit('stop');
}

/* --------------------------------------------------------- write methods */

function requireLive() {
	if (state.mode === 'mock' || state.mode === 'down' || state.demoForced || state.demoUser)
		return Promise.reject(serviceError());
	return null;
}

function assertOk(res) {
	if (res && res.ok === false)
		throw new Error(firstString(res.error, res.message, 'operation failed'));
	return res;
}

function clearBuffer() {
	var blocked = requireLive();
	if (blocked)
		return blocked;
	return callClear().then(assertOk);
}

function setConfig(config) {
	var blocked = requireLive();
	if (blocked)
		return blocked;
	/* zte.auditd expects {"json":"<json object text>"} (C string attribute),
	 * which also matches the frozen frontend contract config_set {json}. */
	var payload = JSON.stringify(config || {});
	return callConfigSet(payload).then(assertOk);
}

/* ----------------------------------------------------------------- misc */

/* "Retry / probe" clears any demo mode and re-probes the real ubus object. */
function retry() {
	state.demoUser = false;
	state.demoForced = false;
	state.mode = null;
	state.lastError = null;
	return status();
}

function getMode() {
	return state.mode;
}

function getLastError() {
	return state.lastError;
}

function configToDraft(cfg) {
	cfg = cfg || {};
	return {
		enabled: !!cfg.enabled,
		http: !!cfg.http,
		tls: !!cfg.tls,
		dns: !!cfg.dns,
		quic_meta: !!cfg.quic_meta,
		quic: !!cfg.quic,
		mask_mac: !!cfg.mask_mac,
		mask_ip: !!cfg.mask_ip,
		persist: !!cfg.persist,
		retain_days: int(cfg.retain_days, 3),
		max_mb: int(cfg.max_mb, 16)
	};
}

function draftToConfig(draft, quicSupported) {
	draft = draft || {};
	var out = {
		enabled: draft.enabled ? 1 : 0,
		http: draft.http ? 1 : 0,
		tls: draft.tls ? 1 : 0,
		dns: draft.dns ? 1 : 0,
		quic_meta: draft.quic_meta ? 1 : 0,
		mask_mac: draft.mask_mac ? 1 : 0,
		mask_ip: draft.mask_ip ? 1 : 0,
		persist: draft.persist ? 1 : 0,
		retain_days: Math.max(1, Math.min(30, int(draft.retain_days, 3))),
		max_mb: Math.max(1, Math.min(128, int(draft.max_mb, 16)))
	};
	/* Only send the experimental field when the daemon exposes it; old
	 * firmware would reject/ignore unknown config keys. */
	if (quicSupported)
		out.quic = draft.quic ? 1 : 0;
	return out;
}

return baseclass.extend({
	RPC_OBJECT: RPC_OBJECT,
	RANGE_OPTIONS: RANGE_OPTIONS,
	REFRESH_OPTIONS: REFRESH_OPTIONS,
	PAGE_SIZES: PAGE_SIZES,
	LIMIT_MAX: LIMIT_MAX,

	status: status,
	devices: devices,
	rank: rank,
	rankDefaultQuery: rankDefaultQuery,
	list: list,
	configGet: configGet,
	exportCsv: exportCsv,
	clearBuffer: clearBuffer,
	renameDevice: renameDevice,
	setConfig: setConfig,
	retry: retry,
	probeStatus: probeStatus,
	enableDemo: enableDemo,
	stopDemo: stopDemo,
	isDemoForced: isDemoForced,

	readMaster: readMaster,
	readSqm: readSqm,
	persistEnabled: persistEnabled,
	startService: startService,
	stopService: stopService,
	execInit: execInit,

	getMode: getMode,
	getLastError: getLastError,
	isMocking: isMocking,
	getRefreshMs: getRefreshMs,
	setRefreshMs: setRefreshMs,
	getPaused: getPaused,
	setPaused: setPaused,
	getAlias: getAlias,
	setAlias: setAlias,
	applyAliases: applyAliases,
	buildFilter: buildFilter,
	normalizeStatus: normalizeStatus,
	normalizeConfig: normalizeConfig,
	normalizeList: normalizeList,
	normalizeDevices: normalizeDevices,
	decorateDevices: decorateDevices,
	decorateRecords: decorateRecords,
	configToDraft: configToDraft,
	draftToConfig: draftToConfig
});
