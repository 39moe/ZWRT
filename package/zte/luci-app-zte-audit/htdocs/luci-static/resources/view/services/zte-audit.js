'use strict';
'require view';
'require dom';
'require poll';
'require rpc';
'require uci';
'require fs';
'require ui';

var callAuditStatus = rpc.declare({
	object: 'zte.audit',
	method: 'status',
	expect: { }
});

var callAuditList = rpc.declare({
	object: 'zte.audit',
	method: 'list',
	params: [ 'limit', 'offset', 'mac', 'proto', 'action', 'q', 'since', 'until', 'sort' ],
	expect: { }
});

var callAuditSummary = rpc.declare({
	object: 'zte.audit',
	method: 'summary',
	params: [ 'window' ],
	expect: { }
});

var callAuditClients = rpc.declare({
	object: 'zte.audit',
	method: 'clients',
	expect: { }
});

var callAuditDomains = rpc.declare({
	object: 'zte.audit',
	method: 'domains',
	expect: { }
});

var callAuditRules = rpc.declare({
	object: 'zte.audit',
	method: 'rules',
	expect: { }
});

var callAuditLogs = rpc.declare({
	object: 'zte.audit',
	method: 'logs',
	params: [ 'limit' ],
	expect: { }
});

var callAuditClear = rpc.declare({
	object: 'zte.audit',
	method: 'clear',
	expect: { }
});

var callUciCommit = rpc.declare({
	object: 'uci',
	method: 'commit',
	params: [ 'config' ]
});

var SQM_CAT_NAMES = {
	1: '游戏对战',
	2: '实时通话',
	3: '直播互动',
	4: '影音流媒',
	5: '社交通讯',
	6: '网页资讯',
	7: '办公协作',
	8: '云盘同步',
	9: '高速下载',
	10: '代理隧道',
	11: 'P2P传输',
	12: '系统控制'
};

var PAGE_SIZES = [ 50, 100, 200 ];
var MAX_RULES = 24;

var FILTER_WINDOWS = [
	[ 0, '全部时间' ],
	[ 900, '最近 15 分钟' ],
	[ 3600, '最近 1 小时' ],
	[ 21600, '最近 6 小时' ],
	[ 86400, '最近 24 小时' ]
];

var OVERVIEW_WINDOWS = [
	[ 900, '15 分钟' ],
	[ 3600, '1 小时' ],
	[ 21600, '6 小时' ],
	[ 86400, '24 小时' ],
	[ 0, '全部' ]
];

var SORT_OPTIONS = [
	[ 'time_desc', '最新优先' ],
	[ 'hits_desc', '命中最高' ],
	[ 'time_asc', '最早优先' ],
	[ 'hits_asc', '命中最低' ]
];

var CHART_SERIES = [
	{ key: 'dns', label: 'DNS', cls: 'zaudit-series-dns' },
	{ key: 'http', label: 'HTTP', cls: 'zaudit-series-http' },
	{ key: 'tls', label: 'TLS', cls: 'zaudit-series-tls' },
	{ key: 'quic', label: 'QUIC', cls: 'zaudit-series-quic' },
	{ key: 'l4', label: 'L4', cls: 'zaudit-series-l4' }
];

var DEFAULT_SETTINGS = {
	enabled: false,
	quic_decrypt: true,
	log_dns: true,
	log_l4: false,
	persist: false,
	quic_budget_pps: 2000,
	dedup_window_sec: 10,
	max_records: 2048,
	persist_interval_sec: 300
};

var SETTING_FIELDS = {
	quic_budget_pps: { label: 'QUIC 解密速率预算 (包/秒)', min: 100, max: 20000, hint: '100–20000，达到预算后暂停 QUIC 首包解密并计入预算跳过。' },
	dedup_window_sec: { label: '并发连接聚合时间窗 (秒)', min: 0, max: 120, hint: '0 表示不合并；大于 0 时把时间窗内同终端同目标的记录合并计数。' },
	max_records: { label: '内存保留聚合记录上限', min: 128, max: 4096, hint: '128–4096，环形缓冲上限，降低可减少内存占用。' },
	persist_interval_sec: { label: '持久化快照写入间隔 (秒)', min: 60, max: 86400, hint: '60–86400，仅在开启持久化时按周期写入 ≤96 KiB 快照。' }
};

var RULE_FIELDS = [
	[ 'host', '域名 / SNI' ],
	[ 'extra', '扩展信息 (ALPN 等)' ],
	[ 'ip', 'IP 地址' ],
	[ 'mac', 'MAC 地址' ],
	[ 'proto', 'L7 协议' ],
	[ 'l4', 'L4 协议' ],
	[ 'action', '审计动作' ],
	[ 'port', '端口 (本地/远端)' ]
];

var RULE_MATCHES = [
	[ 'contains', '包含' ],
	[ 'exact', '精确' ],
	[ 'suffix', '后缀' ],
	[ 'prefix', '前缀' ]
];

var RULE_SEVERITIES = [
	[ 'info', '信息' ],
	[ 'warn', '警告' ],
	[ 'alert', '告警' ]
];

var RULE_MAIN_TABS = [];

function fmtTime(ts, withDate) {
	if (!ts)
		return '-';
	var d = new Date(Number(ts) * 1000);
	var pad = function(n) { return n < 10 ? '0' + n : '' + n; };
	var t = pad(d.getHours()) + ':' + pad(d.getMinutes()) + ':' + pad(d.getSeconds());
	if (withDate === false)
		return t;
	return (d.getFullYear() !== new Date().getFullYear() ? d.getFullYear() + '-' : '') +
	       pad(d.getMonth() + 1) + '-' + pad(d.getDate()) + ' ' + t;
}

function fmtNum(n) {
	return Number(n || 0).toLocaleString();
}

function fmtClock(ts, withSeconds) {
	if (!ts)
		return '-';
	var d = new Date(Number(ts) * 1000);
	var pad = function(n) { return n < 10 ? '0' + n : '' + n; };
	var s = pad(d.getHours()) + ':' + pad(d.getMinutes());
	if (withSeconds)
		s += ':' + pad(d.getSeconds());
	return s;
}

function windowLabel(win) {
	for (var i = 0; i < FILTER_WINDOWS.length; i++)
		if (FILTER_WINDOWS[i][0] === Number(win))
			return FILTER_WINDOWS[i][1];
	return '全部时间';
}

function overviewWindowLabel(win) {
	for (var i = 0; i < OVERVIEW_WINDOWS.length; i++)
		if (OVERVIEW_WINDOWS[i][0] === Number(win))
			return OVERVIEW_WINDOWS[i][1];
	return '1 小时';
}

function clampInt(val, min, max, def) {
	var n = Number(val);
	if (!Number.isFinite(n) || String(val).trim() === '')
		return def;
	n = Math.round(n);
	if (n < min) return min;
	if (n > max) return max;
	return n;
}

function parseLooseInt(val) {
	var s = String(val == null ? '' : val).trim();
	if (!/^-?\d+$/.test(s))
		return NaN;
	return parseInt(s, 10);
}

function sanitizeRuleId(id) {
	return String(id || '').replace(/[^a-zA-Z0-9_]/g, '');
}

function protoBadgeClass(proto) {
	if (!proto)
		return 'zaudit-badge zaudit-b-l4';
	if (proto.indexOf('QUIC') === 0)
		return 'zaudit-badge zaudit-b-quic';
	if (proto === 'TLS')
		return 'zaudit-badge zaudit-b-tls';
	if (proto === 'HTTP')
		return 'zaudit-badge zaudit-b-http';
	if (proto === 'DNS')
		return 'zaudit-badge zaudit-b-dns';
	return 'zaudit-badge zaudit-b-l4';
}

function dnsQtypeLabel(qtype) {
	var m = { 1: 'A', 28: 'AAAA', 65: 'HTTPS', 64: 'SVCB', 5: 'CNAME', 15: 'MX', 16: 'TXT', 33: 'SRV' };
	return m[qtype] || (qtype ? 'TYPE' + qtype : '');
}

function auxLabel(proto, aux) {
	var n = Number(aux || 0);
	if (!n)
		return '';
	if (proto === 'DNS')
		return dnsQtypeLabel(n);
	if (n === 0x0303)
		return 'TLS 1.2';
	if (n === 0x0304)
		return 'TLS 1.3';
	return '0x' + n.toString(16).toUpperCase();
}

function ruleFieldLabel(field) {
	for (var i = 0; i < RULE_FIELDS.length; i++)
		if (RULE_FIELDS[i][0] === field)
			return RULE_FIELDS[i][1];
	return field || '-';
}

function ruleSeverityLabel(sev) {
	for (var i = 0; i < RULE_SEVERITIES.length; i++)
		if (RULE_SEVERITIES[i][0] === sev)
			return RULE_SEVERITIES[i][1];
	return sev || '-';
}

function ruleSeverityClass(sev) {
	if (sev === 'alert')
		return 'zaudit-badge zaudit-b-alert';
	if (sev === 'warn')
		return 'zaudit-badge zaudit-b-warn';
	return 'zaudit-badge zaudit-b-tag';
}

function ruleMatchLabel(match) {
	for (var i = 0; i < RULE_MATCHES.length; i++)
		if (RULE_MATCHES[i][0] === match)
			return RULE_MATCHES[i][1];
	return match || '-';
}

function nonNull(arr) {
	return arr.filter(function(x) {
		return x !== null && x !== undefined && x !== false;
	});
}

function emptySummary() {
	return {
		now: 0, window_sec: 3600, since: 0, bucket_sec: 60, all_time: false,
		records: 0, total_hits: 0, dns_hits: 0, http_hits: 0, tls_hits: 0,
		quic_hits: 0, l4_hits: 0, block_hits: 0, unique_domains: 0,
		unique_clients: 0, rules_enabled: 0, rule_hits: 0,
		buckets: [], top_domains: [], top_clients: [], top_rules: []
	};
}

function emptyData(status) {
	return {
		status: status || { running: 0, enabled: 0 },
		list: { records: [], total_matched: 0 },
		clients: { clients: [] },
		domains: { domains: [] },
		rules: { rules: [], total: 0, enabled: 0, invalid: 0, total_hits: 0 },
		logs: { logs: [], stored: 0, total: 0 },
		summary: emptySummary()
	};
}

function resolveAuditSection(createIfMissing) {
	if (uci.get('zte_audit', 'global'))
		return 'global';
	var secs = uci.sections('zte_audit', 'audit');
	if (secs && secs.length && secs[0]['.name'])
		return secs[0]['.name'];
	if (createIfMissing) {
		uci.add('zte_audit', 'audit', 'global');
		return 'global';
	}
	return 'global';
}

function validateRuleEntry(r) {
	var errs = {};
	var value = String(r.value == null ? '' : r.value).trim();
	if (!value) {
		errs.value = '匹配值不能为空';
		return errs;
	}
	if (value.length >= 128)
		errs.value = '匹配值长度不能超过 127 个字符';
	if (r.field === 'port') {
		if (!/^\d+$/.test(value) || Number(value) < 1 || Number(value) > 65535)
			errs.value = '端口必须为 1–65535 的整数';
	} else if (r.field === 'mac' && r.match === 'exact') {
		if (!/^([0-9a-fA-F]{2}[:-]){5}[0-9a-fA-F]{2}$/.test(value))
			errs.value = 'MAC 精确匹配格式应为 AA:BB:CC:DD:EE:FF';
	} else if (r.field === 'ip' && r.match === 'exact') {
		if (!/^(\d{1,3}\.){3}\d{1,3}$/.test(value) && value.indexOf(':') < 0)
			errs.value = 'IP 精确匹配需填写合法的 IPv4 或 IPv6 地址';
	} else if (r.field === 'proto') {
		var protos = [ 'DNS', 'HTTP', 'TLS', 'QUIC', 'QUICv2', 'L4' ];
		if (protos.indexOf(value.toUpperCase()) < 0)
			errs.value = '协议需为 DNS / HTTP / TLS / QUIC / QUICv2 / L4';
		else if (protos.indexOf(value.toUpperCase()) >= 0)
			value = value.toUpperCase();
	} else if (r.field === 'action') {
		var acts = [ 'ALLOW', 'SQM_BLOCK', 'BLOCK' ];
		if (acts.indexOf(value.toUpperCase()) < 0)
			errs.value = '动作需为 ALLOW 或 SQM_BLOCK';
	} else if (r.field === 'l4') {
		var l4s = [ 'TCP', 'UDP', 'IP' ];
		if (l4s.indexOf(value.toUpperCase()) < 0)
			errs.value = 'L4 协议需为 TCP / UDP / IP';
	}
	if (!String(r.name || '').trim())
		errs.name = '规则名称不能为空';
	return errs;
}

function escHtml(s) {
	return String(s == null ? '' : s).replace(/[&<>"']/g, function(c) {
		return ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' })[c];
	});
}

function fmtCompact(n) {
	var v = Number(n || 0);
	if (v >= 1000000)
		return (v / 1000000).toFixed(1) + 'M';
	if (v >= 10000)
		return (v / 1000).toFixed(1) + 'k';
	return fmtNum(v);
}

function niceCeil(v) {
	if (!(v > 0))
		return 1;
	var steps = [ 1, 1.5, 2, 2.5, 3, 4, 5, 6, 8, 10 ];
	var exp = Math.pow(10, Math.floor(Math.log10(v)));
	var frac = v / exp;

	for (var i = 0; i < steps.length; i++)
		if (frac <= steps[i] + 1e-9)
			return steps[i] * exp;
	return 10 * exp;
}

function fmtAxis(v) {
	var n = Number(v || 0);
	if (Math.abs(n - Math.round(n)) < 1e-6)
		return fmtNum(Math.round(n));
	return n.toFixed(1);
}

function buildTrendSvg(s) {
	var buckets = (s && s.buckets) || [];
	var bucketSec = Number((s && s.bucket_sec) || 60);
	var W = 640, H = 212, L = 46, R = 636, T = 18, B = 172, PH = B - T;
	var maxTotal = 0;

	if (!buckets.length)
		return '';
	buckets.forEach(function(b) {
		var total = Number(b.dns || 0) + Number(b.http || 0) + Number(b.tls || 0) +
			Number(b.quic || 0) + Number(b.l4 || 0);

		if (total > maxTotal)
			maxTotal = total;
	});
	if (maxTotal < 1)
		maxTotal = 1;
	var scaleMax = niceCeil(maxTotal);
	var slot = (R - L) / buckets.length;
	var bw = Math.max(4, slot * 0.64);
	var parts = [
		'<svg class="zaudit-chart-svg" viewBox="0 0 ' + W + ' ' + H +
		'" role="img" aria-label="协议活动趋势图" xmlns="http://www.w3.org/2000/svg">',
		'<title>协议活动趋势</title>',
		'<desc>按时间桶统计 DNS、HTTP、TLS、QUIC 与 L4 命中次数以及 SQM 阻断标记。</desc>'
	];

	[ 0, 0.5, 1 ].forEach(function(frac) {
		var y = B - PH * frac;

		parts.push('<line class="zaudit-grid-line" x1="' + L + '" y1="' + y +
			   '" x2="' + R + '" y2="' + y + '"/>');
		parts.push('<text class="zaudit-axis-text" x="' + (L - 6) + '" y="' +
			   (y + 4) + '" text-anchor="end">' +
			   escHtml(fmtAxis(scaleMax * frac)) + '</text>');
	});

	buckets.forEach(function(b, idx) {
		var vals = {
			dns: Number(b.dns || 0),
			http: Number(b.http || 0),
			tls: Number(b.tls || 0),
			quic: Number(b.quic || 0),
			l4: Number(b.l4 || 0)
		};
		var total = vals.dns + vals.http + vals.tls + vals.quic + vals.l4;
		var x = L + idx * slot + (slot - bw) / 2;
		var bottom = B;
		var tip = fmtClock(b.ts, bucketSec < 60) + ' · 共 ' + fmtNum(total) +
			' 次 · DNS ' + fmtNum(vals.dns) + ' / HTTP ' + fmtNum(vals.http) +
			' / TLS ' + fmtNum(vals.tls) + ' / QUIC ' + fmtNum(vals.quic) +
			' / L4 ' + fmtNum(vals.l4) +
			(Number(b.block || 0) > 0 ? ' · 阻断 ' + fmtNum(b.block) : '');

		parts.push('<g class="zaudit-trend-bar"><title>' + escHtml(tip) + '</title>');
		if (total > 0) {
			CHART_SERIES.forEach(function(series) {
				var v = vals[series.key];

				if (!v)
					return;
				var h = Math.max(0.7, (v / scaleMax) * PH);

				bottom -= h;
				parts.push('<rect class="' + series.cls + '" x="' + x.toFixed(1) +
					   '" y="' + bottom.toFixed(1) + '" width="' + bw.toFixed(1) +
					   '" height="' + h.toFixed(1) + '" rx="1"/>');
			});
		}
		parts.push('</g>');
		if (Number(b.block || 0) > 0) {
			var topY = B - Math.max(1, (total / scaleMax) * PH) - 4;

			parts.push('<circle class="zaudit-bar-block" cx="' + (x + bw / 2).toFixed(1) +
				   '" cy="' + Math.max(T - 1, topY).toFixed(1) +
				   '" r="2.6"><title>阻断 ' + escHtml(fmtNum(b.block)) +
				   ' 次</title></circle>');
		}
	});

	var step = Math.max(1, Math.ceil(buckets.length / 6));
	for (var i = 0; i < buckets.length; i += step) {
		var cx = L + i * slot + slot / 2;

		parts.push('<text class="zaudit-axis-text" x="' + cx.toFixed(1) +
			   '" y="' + (B + 18) + '" text-anchor="middle">' +
			   escHtml(fmtClock(buckets[i].ts, bucketSec < 60)) + '</text>');
	}
	parts.push('</svg>');
	return parts.join('');
}

function buildDonutSvg(s) {
	var values = [
		{ key: 'dns_hits', label: 'DNS', cls: 'zaudit-donut-dns' },
		{ key: 'http_hits', label: 'HTTP', cls: 'zaudit-donut-http' },
		{ key: 'tls_hits', label: 'TLS', cls: 'zaudit-donut-tls' },
		{ key: 'quic_hits', label: 'QUIC', cls: 'zaudit-donut-quic' },
		{ key: 'l4_hits', label: 'L4', cls: 'zaudit-donut-l4' }
	];
	var total = 0, offset = 0, r = 62, circ = 2 * Math.PI * r;
	var parts = [
		'<svg class="zaudit-donut-svg" viewBox="0 0 180 180" role="img" aria-label="协议分布环形图" xmlns="http://www.w3.org/2000/svg">',
		'<title>协议分布</title>',
		'<desc>按命中次数统计各协议占比。</desc>',
		'<circle class="zaudit-donut-track" cx="90" cy="90" r="' + r +
		'" fill="none" stroke-width="22"/>'
	];

	values.forEach(function(v) {
		total += Number(s && s[v.key] ? s[v.key] : 0);
	});
	if (total <= 0) {
		parts.push('<text class="zaudit-donut-center-val" x="90" y="90" text-anchor="middle">0</text>');
		parts.push('<text class="zaudit-donut-center-label" x="90" y="109" text-anchor="middle">命中</text>');
		parts.push('</svg>');
		return parts.join('');
	}
	values.forEach(function(v) {
		var val = Number(s && s[v.key] ? s[v.key] : 0);

		if (!val)
			return;
		var len = (val / total) * circ;

		parts.push('<circle class="' + v.cls + '" cx="90" cy="90" r="' + r +
			   '" fill="none" stroke-width="22" stroke-dasharray="' +
			   len.toFixed(2) + ' ' + (circ - len).toFixed(2) +
			   '" stroke-dashoffset="' + (-offset).toFixed(2) +
			   '" transform="rotate(-90 90 90)"><title>' +
			   escHtml(v.label + ': ' + fmtNum(val) + ' (' +
				    (val * 100 / total).toFixed(1) + '%)') + '</title></circle>');
		offset += len;
	});
	parts.push('<text class="zaudit-donut-center-val" x="90" y="90" text-anchor="middle">' +
		   escHtml(fmtCompact(total)) + '</text>');
	parts.push('<text class="zaudit-donut-center-label" x="90" y="109" text-anchor="middle">命中</text>');
	parts.push('</svg>');
	return parts.join('');
}

return view.extend({
	activeTab: 'overview',
	filterMac: '',
	filterProto: '',
	filterAction: '',
	filterQuery: '',
	filterWindow: 0,
	filterSort: 'time_desc',
	overviewWindow: 3600,
	page: 1,
	pageSize: 100,
	autoRefresh: true,
	lastData: null,
	lastUpdated: null,
	appMap: null,
	_reqGen: 0,
	_inFlight: false,
	_saving: false,
	_loading: false,
	_lastError: null,
	_sig: '',
	_exporting: false,
	_draft: null,
	_rulesDraft: null,
	_rulesRemoved: [],
	_newRuleSeq: 0,

	parseSqmApps: function(raw) {
		var map = {};
		if (!raw || typeof raw !== 'object')
			return map;
		var list = Array.isArray(raw.apps) ? raw.apps : (Array.isArray(raw) ? raw : null);
		if (list) {
			list.forEach(function(it) {
				if (it && it.id && it.name)
					map[Number(it.id)] = String(it.name);
			});
		} else {
			Object.keys(raw).forEach(function(k) {
				var id = Number(k);
				if (id > 0 && typeof raw[k] === 'string')
					map[id] = raw[k];
				else if (id > 0 && raw[k] && raw[k].name)
					map[id] = String(raw[k].name);
			});
		}
		return map;
	},

	lookupAppBadge: function(appId, catId) {
		var aid = Number(appId || 0);
		var cid = Number(catId || 0);
		if (aid > 0 && this.appMap && this.appMap[aid])
			return this.appMap[aid];
		if (cid > 0 && SQM_CAT_NAMES[cid])
			return SQM_CAT_NAMES[cid];
		return '';
	},

	readUciSettings: function() {
		var sid = resolveAuditSection(false);
		var num = function(key, def) {
			var raw = uci.get('zte_audit', sid, key);
			return clampInt(raw == null || raw === '' ? def : raw,
				SETTING_FIELDS[key] ? SETTING_FIELDS[key].min : 0,
				SETTING_FIELDS[key] ? SETTING_FIELDS[key].max : 999999,
				def);
		};
		return {
			enabled: uci.get('zte_audit', sid, 'enabled') === '1',
			quic_decrypt: uci.get('zte_audit', sid, 'quic_decrypt') !== '0',
			log_dns: uci.get('zte_audit', sid, 'log_dns') !== '0',
			log_l4: uci.get('zte_audit', sid, 'log_l4') === '1',
			persist: uci.get('zte_audit', sid, 'persist') === '1',
			quic_budget_pps: num('quic_budget_pps', 2000),
			dedup_window_sec: num('dedup_window_sec', 10),
			max_records: num('max_records', 2048),
			persist_interval_sec: num('persist_interval_sec', 300)
		};
	},

	settingsToDraft: function(s) {
		return {
			enabled: !!s.enabled,
			quic_decrypt: !!s.quic_decrypt,
			log_dns: !!s.log_dns,
			log_l4: !!s.log_l4,
			persist: !!s.persist,
			quic_budget_pps: String(s.quic_budget_pps),
			dedup_window_sec: String(s.dedup_window_sec),
			max_records: String(s.max_records),
			persist_interval_sec: String(s.persist_interval_sec)
		};
	},

	ensureDraft: function() {
		if (!this._draft)
			this._draft = this.settingsToDraft(this.readUciSettings());
		return this._draft;
	},

	draftDirty: function() {
		if (!this._draft)
			return false;
		var base = this.settingsToDraft(this.readUciSettings());
		return JSON.stringify(base) !== JSON.stringify(this._draft);
	},

	validateSettingsDraft: function() {
		var draft = this.ensureDraft();
		var errors = {};
		Object.keys(SETTING_FIELDS).forEach(function(key) {
			var spec = SETTING_FIELDS[key];
			var raw = String(draft[key] == null ? '' : draft[key]).trim();
			var v = parseLooseInt(raw);
			if (raw === '' || Number.isNaN(v))
				errors[key] = '请输入 ' + spec.min + '–' + spec.max + ' 的整数';
			else if (v < spec.min || v > spec.max)
				errors[key] = '取值范围 ' + spec.min + '–' + spec.max;
		});
		return errors;
	},

	settingsFromDraft: function() {
		var draft = this.ensureDraft();
		return {
			enabled: !!draft.enabled,
			quic_decrypt: !!draft.quic_decrypt,
			log_dns: !!draft.log_dns,
			log_l4: !!draft.log_l4,
			persist: !!draft.persist,
			quic_budget_pps: parseLooseInt(draft.quic_budget_pps),
			dedup_window_sec: parseLooseInt(draft.dedup_window_sec),
			max_records: parseLooseInt(draft.max_records),
			persist_interval_sec: parseLooseInt(draft.persist_interval_sec)
		};
	},

	load: function() {
		if (!document.getElementById('zaudit-css')) {
			var link = document.createElement('link');
			link.id = 'zaudit-css';
			link.rel = 'stylesheet';
			link.href = L.resource('zte-audit/zte-audit.css') + '?v=1.0.0-r7';
			document.head.appendChild(link);
		}
		return Promise.all([
			uci.load('zte_audit'),
			L.resolveDefault(callAuditStatus(), { running: 0, enabled: 0 }),
			L.resolveDefault(fs.read_direct('/tmp/run/sqm-npu-apps.json', 'json'), null)
		]).then(L.bind(function(res) {
			var st = res[1] || { running: 0, enabled: 0 };
			this.appMap = this.parseSqmApps(res[2]);
			if (!st.running) {
				return emptyData(st);
			}
			var offset = (this.page - 1) * this.pageSize;
			var since = this.listSince();
			return Promise.all([
				L.resolveDefault(callAuditList(this.pageSize, offset, this.filterMac, this.filterProto, this.filterAction, this.filterQuery, since, 0, this.filterSort), null),
				L.resolveDefault(callAuditClients(), null),
				L.resolveDefault(callAuditDomains(), null),
				L.resolveDefault(callAuditSummary(this.overviewWindow), null)
			]).then(function(sub) {
				var data = emptyData(st);
				if (sub[0]) data.list = sub[0];
				if (sub[1]) data.clients = sub[1];
				if (sub[2]) data.domains = sub[2];
				if (sub[3]) data.summary = sub[3];
				return data;
			});
		}, this));
	},

	fetchLive: function() {
		var self = this;
		return callAuditStatus().then(L.bind(function(st) {
			st = st || { running: 0, enabled: 0 };
			var data = emptyData(st);
			if (!st.running)
				return data;
			if (this.lastData) {
				data.list = this.lastData.list || data.list;
				data.clients = this.lastData.clients || data.clients;
				data.domains = this.lastData.domains || data.domains;
				data.rules = this.lastData.rules || data.rules;
				data.logs = this.lastData.logs || data.logs;
				data.summary = this.lastData.summary || data.summary;
			}
			if (this.activeTab === 'overview') {
				return L.resolveDefault(callAuditSummary(this.overviewWindow), null)
					.then(function(sum) {
						if (sum)
							data.summary = sum;
						return data;
					});
			}
			var offset = (this.page - 1) * this.pageSize;
			var since = self.listSince();
			var jobs = [
				L.resolveDefault(callAuditList(this.pageSize, offset, this.filterMac, this.filterProto, this.filterAction, this.filterQuery, since, 0, this.filterSort), null),
				L.resolveDefault(callAuditClients(), null),
				L.resolveDefault(callAuditDomains(), null)
			];
			if (this.activeTab === 'rules') {
				jobs.push(L.resolveDefault(callAuditRules(), null));
				jobs.push(L.resolveDefault(callAuditLogs(64), null));
			}
			return Promise.all(jobs).then(L.bind(function(sub) {
				if (sub[0]) data.list = sub[0];
				if (sub[1]) data.clients = sub[1];
				if (sub[2]) data.domains = sub[2];
				if (this.activeTab === 'rules') {
					if (sub[3]) data.rules = sub[3];
					if (sub[4]) data.logs = sub[4];
				}
				return data;
			}, this));
		}, this));
	},

	waitAuditState: function(wantEnabled, triesLeft) {
		var self = this;
		var isUp = function(st) {
			return !!(st && st.running && st.enabled);
		};
		var probe = Promise.resolve(callAuditStatus()).catch(function() {
			return { running: 0, enabled: 0 };
		});
		return probe.then(function(st) {
			if (isUp(st) === wantEnabled || triesLeft <= 0)
				return isUp(st) === wantEnabled;
			return new Promise(function(resolve) {
				window.setTimeout(resolve, 200);
			}).then(function() {
				return self.waitAuditState(wantEnabled, triesLeft - 1);
			});
		});
	},

	saveSettings: function(settings) {
		var self = this;
		var sid = resolveAuditSection(true);
		var qpps = clampInt(settings.quic_budget_pps, 100, 20000, 2000);
		var dedup = clampInt(settings.dedup_window_sec, 0, 120, 10);
		var maxr = clampInt(settings.max_records, 128, 4096, 2048);
		var pinter = clampInt(settings.persist_interval_sec, 60, 86400, 300);
		var wantEn = !!settings.enabled;

		if (this._saving)
			return Promise.resolve();
		this._saving = true;
		this.refreshDomOnly();

		uci.set('zte_audit', sid, 'enabled', wantEn ? '1' : '0');
		uci.set('zte_audit', sid, 'quic_decrypt', settings.quic_decrypt ? '1' : '0');
		uci.set('zte_audit', sid, 'log_dns', settings.log_dns ? '1' : '0');
		uci.set('zte_audit', sid, 'log_l4', settings.log_l4 ? '1' : '0');
		uci.set('zte_audit', sid, 'persist', settings.persist ? '1' : '0');
		uci.set('zte_audit', sid, 'quic_budget_pps', String(qpps));
		uci.set('zte_audit', sid, 'dedup_window_sec', String(dedup));
		uci.set('zte_audit', sid, 'max_records', String(maxr));
		uci.set('zte_audit', sid, 'persist_interval_sec', String(pinter));

		return uci.save()
			.then(function() {
				/* Direct commit avoids uci.apply() 90s rollback race (Issues #14/#40) */
				return callUciCommit('zte_audit');
			})
			.then(function() {
				uci.unload('zte_audit');
				return uci.load('zte_audit');
			})
			.then(function() {
				return fs.exec('/etc/init.d/zte-audit', [ 'reload' ]);
			})
			.then(function(res) {
				if (res && typeof res.code === 'number' && res.code !== 0) {
					var msg = (res.stderr && res.stderr.trim()) || ('reload 退出码 ' + res.code);
					throw new Error(msg);
				}
				return self.waitAuditState(wantEn, 30);
			})
			.then(function(reached) {
				self._saving = false;
				self._draft = self.settingsToDraft(self.readUciSettings());
				if (!reached) {
					ui.addNotification(null, E('p',
						wantEn ? '配置已保存，但审计守护进程尚未就绪；请稍后刷新或检查运行日志。'
						      : '配置已保存，但审计守护进程未在预期时间内停止；请检查运行日志。'),
						'warning');
				} else {
					ui.addTimeLimitedNotification(null, E('p', 'NPU 行为审计配置已生效。'), 3000, 'notice');
				}
				return self.refreshView(true);
			})
			.catch(function(err) {
				self._saving = false;
				self._draft = self.settingsToDraft(self.readUciSettings());
				var msg = (err && err.message) ? err.message : String(err);
				ui.addNotification(null, E('p', '保存配置失败: ' + msg), 'danger');
				self.refreshDomOnly();
			});
	},

	resetDraftFromUci: function() {
		this._draft = this.settingsToDraft(this.readUciSettings());
	},

	ensureRulesDraft: function() {
		if (this._rulesDraft)
			return this._rulesDraft;
		var secs = uci.sections('zte_audit', 'rule') || [];
		this._rulesDraft = secs.map(function(sec) {
			return {
				_key: sec['.name'],
				id: sec['.name'],
				name: sec.name || sec['.name'] || '',
				enabled: sec.enabled !== '0',
				field: sec.field || 'host',
				match: sec.match || 'contains',
				value: sec.value || '',
				severity: sec.severity || 'warn',
				_new: false
			};
		});
		this._rulesRemoved = [];
		return this._rulesDraft;
	},

	rulesDirty: function() {
		if (!this._rulesDraft)
			return false;
		if (this._rulesRemoved.length)
			return true;
		var saved = (uci.sections('zte_audit', 'rule') || []).map(function(sec) {
			return {
				id: sec['.name'],
				name: sec.name || sec['.name'] || '',
				enabled: sec.enabled !== '0',
				field: sec.field || 'host',
				match: sec.match || 'contains',
				value: sec.value || '',
				severity: sec.severity || 'warn'
			};
		});
		var cur = this._rulesDraft.map(function(r) {
			return {
				id: r.id || null,
				name: r.name || '',
				enabled: !!r.enabled,
				field: r.field || 'host',
				match: r.match || 'contains',
				value: r.value || '',
				severity: r.severity || 'warn'
			};
		});
		return JSON.stringify(saved) !== JSON.stringify(cur);
	},

	addRule: function() {
		var list = this.ensureRulesDraft();
		if (list.length >= MAX_RULES) {
			ui.addTimeLimitedNotification(null, E('p', '规则数量已达上限 ' + MAX_RULES + ' 条。'), 2500, 'notice');
			return;
		}
		list.push({
			_key: 'new_' + (++this._newRuleSeq),
			id: null,
			name: '新规则',
			enabled: true,
			field: 'host',
			match: 'contains',
			value: '',
			severity: 'warn',
			_new: true
		});
		this.refreshDomOnly();
	},

	removeRule: function(idx) {
		var list = this.ensureRulesDraft();
		var r = list[idx];
		if (!r)
			return;
		if (r.id)
			this._rulesRemoved.push(r.id);
		list.splice(idx, 1);
		this.refreshDomOnly();
	},

	saveRules: function() {
		var self = this;
		var list = this.ensureRulesDraft();
		var bad = [];
		list.forEach(function(r, idx) {
			var errs = validateRuleEntry(r);
			if (Object.keys(errs).length)
				bad.push({ idx: idx, name: r.name || ('#' + (idx + 1)), errs: errs });
		});
		if (bad.length) {
			ui.addNotification(null, E('p', '规则校验失败：' + bad.map(function(b) {
				return b.name + '（' + Object.keys(b.errs).map(function(k) { return b.errs[k]; }).join('；') + '）';
			}).join('，')), 'danger');
			this.refreshDomOnly();
			return;
		}
		if (this._saving)
			return;
		this._saving = true;
		this.refreshDomOnly();

		this._rulesRemoved.forEach(function(id) {
			uci.remove('zte_audit', id);
		});
		list.forEach(function(r, idx) {
			var sid = r.id;
			if (!sid) {
				do {
					sid = 'rule_' + Date.now().toString(36) + '_' + idx;
				} while (uci.get('zte_audit', sid));
				uci.add('zte_audit', 'rule', sid);
			}
			var value = String(r.value || '').trim();
			if (r.field === 'proto' || r.field === 'action' || r.field === 'l4')
				value = value.toUpperCase();
			uci.set('zte_audit', sid, 'name', String(r.name || '').trim());
			uci.set('zte_audit', sid, 'enabled', r.enabled ? '1' : '0');
			uci.set('zte_audit', sid, 'field', r.field);
			uci.set('zte_audit', sid, 'match', r.field === 'port' ? 'exact' : r.match);
			uci.set('zte_audit', sid, 'value', value);
			uci.set('zte_audit', sid, 'severity', r.severity || 'warn');
		});

		return uci.save()
			.then(function() {
				return callUciCommit('zte_audit');
			})
			.then(function() {
				uci.unload('zte_audit');
				return uci.load('zte_audit');
			})
			.then(function() {
				return fs.exec('/etc/init.d/zte-audit', [ 'reload' ]);
			})
			.then(function(res) {
				if (res && typeof res.code === 'number' && res.code !== 0)
					throw new Error((res.stderr && res.stderr.trim()) || ('reload 退出码 ' + res.code));
				self._saving = false;
				self._rulesDraft = null;
				self._rulesRemoved = [];
				ui.addTimeLimitedNotification(null, E('p', '审计规则已保存并下发。'), 3000, 'notice');
				return self.refreshView(true);
			})
			.catch(function(err) {
				self._saving = false;
				self._rulesDraft = null;
				self._rulesRemoved = [];
				ui.addNotification(null, E('p', '保存规则失败: ' + ((err && err.message) ? err.message : String(err))), 'danger');
				self.refreshDomOnly();
			});
	},

	buildCsvLines: function(recs) {
		var self = this;
		var lines = [ 'Time,Hits,ClientName,MAC,LAN_IP,LAN_Port,Proto,Action,AppOrCategory,Host,Extra,Peer_IP,Peer_Port,Flags' ];
		recs.forEach(function(r) {
			var flags = [];
			if (r.ech) flags.push('ECH');
			if (r.quic_v2) flags.push('QUICv2');
			if (r.pq_2pkt) flags.push('PQ-2PKT');
			if (r.hw_hash) flags.push('NPU-HASH');
			if (r.local_dns) flags.push('LOCAL-DNS');
			var esc = function(s) {
				var v = String(s == null ? '' : s);
				if (/^[=+\-@]/.test(v))
					v = '\'' + v;
				return '"' + v.replace(/"/g, '""') + '"';
			};
			lines.push([
				esc(fmtTime(r.ts)),
				r.hits || 1,
				esc(r.hostname || ''),
				esc(r.mac && r.mac !== '-' ? r.mac : ''),
				esc(r.lan_ip || ''),
				r.lan_port || 0,
				esc(r.proto || ''),
				esc(r.action || ''),
				esc(self.lookupAppBadge(r.app_id, r.cat_id)),
				esc(r.host || ''),
				esc(r.extra || ''),
				esc(r.peer_ip || ''),
				r.peer_port || 0,
				esc(flags.join('|'))
			].join(','));
		});
		return lines;
	},

	downloadCsv: function(recs) {
		var blob = new Blob([ '\ufeff' + this.buildCsvLines(recs).join('\r\n') ], { type: 'text/csv;charset=utf-8' });
		var objUrl = URL.createObjectURL(blob);
		var a = document.createElement('a');
		a.href = objUrl;
		a.download = 'zte-npu-audit-' + Math.floor(Date.now() / 1000) + '.csv';
		document.body.appendChild(a);
		a.click();
		document.body.removeChild(a);
		window.setTimeout(function() { URL.revokeObjectURL(objUrl); }, 1000);
	},

	exportCsv: function(btn) {
		var self = this;
		if (this._exporting)
			return;
		var current = (this.lastData && this.lastData.list && this.lastData.list.records) || [];
		if (!current.length && !(this.lastData && this.lastData.list && this.lastData.list.total_matched)) {
			ui.addTimeLimitedNotification(null, E('p', '当前无审计记录可导出。'), 2500, 'notice');
			return;
		}
		this._exporting = true;
		var originalText = btn ? btn.textContent : '';
		if (btn) {
			btn.disabled = true;
			btn.textContent = '导出中…';
		}
		var restore = function() {
			self._exporting = false;
			if (btn) {
				btn.disabled = false;
				btn.textContent = originalText;
			}
		};
		var all = [], limit = 200, cap = 4096;

		var next = function(offset) {
			return callAuditList(limit, offset, self.filterMac, self.filterProto, self.filterAction, self.filterQuery, self.listSince(), 0, self.filterSort)
				.then(function(res) {
					var recs = (res && res.records) || [];
					var total = (res && res.total_matched) || 0;
					all = all.concat(recs);
					offset += recs.length;
					if (!recs.length || recs.length < limit || offset >= total || all.length >= cap)
						return all;
					return next(offset);
				})
				.catch(function() {
					return all.length ? all : current;
				});
		};
		next(0).then(function(recs) {
			if (!recs.length) {
				ui.addTimeLimitedNotification(null, E('p', '没有可导出的审计记录。'), 2500, 'notice');
				return;
			}
			self.downloadCsv(recs);
			if (recs.length >= cap)
				ui.addTimeLimitedNotification(null, E('p', '已导出前 ' + recs.length + ' 条匹配记录（单次上限 ' + cap + ' 条）。'), 3500, 'notice');
			else
				ui.addTimeLimitedNotification(null, E('p', '已导出 ' + recs.length + ' 条审计记录。'), 2500, 'notice');
		}).then(restore, restore);
	},

	openRecordDetail: function(r) {
		var self = this;
		var flags = [];
		if (r.ech) flags.push('ECH');
		if (r.quic_v2) flags.push('QUICv2');
		if (r.pq_2pkt) flags.push('PQ-2PKT');
		if (r.hw_hash) flags.push('NPU-HASH');
		if (r.local_dns) flags.push('LOCAL-DNS');
		var appName = (Number(r.app_id) > 0 && this.appMap && this.appMap[Number(r.app_id)]) ?
			String(this.appMap[Number(r.app_id)]) : '';
		var catName = (Number(r.cat_id) > 0 && SQM_CAT_NAMES[Number(r.cat_id)]) ?
			SQM_CAT_NAMES[Number(r.cat_id)] : '';
		var appText = [ appName, catName ].filter(function(s) { return !!s; }).join(' · ') || '-';
		var auxText = auxLabel(r.proto, r.aux);
		var rows = [
			[ '最近时间', fmtTime(r.ts) + (r.first_ts && r.first_ts !== r.ts ? '（首次 ' + fmtTime(r.first_ts) + '）' : '') ],
			[ '聚合次数', '×' + fmtNum(r.hits || 1) ],
			[ '局域网终端', (r.hostname ? r.hostname + ' · ' : '') + (r.lan_ip || '-') ],
			[ '终端 MAC', r.mac || '-' ],
			[ '本地端口', r.lan_port || 0 ],
			[ '协议 / 动作', (r.proto || '-') + ' / ' + (r.action || '-') + (r.l4 ? ' / ' + r.l4 : '') ],
			[ '扩展解码', auxText || '-', true ],
			[ '应用 / 分类', appText, true ],
			[ '访问目标', (r.host || '-') + (r.extra ? '  (' + r.extra + ')' : ''), true ],
			[ '远端地址', (r.peer_ip || '-') + ':' + (r.peer_port || 0), true ],
			[ '特征标记', flags.length ? flags.join(' · ') : '-', true ]
		];
		ui.showModal('审计记录详情', [
			E('div', { 'class': 'zaudit-detail-grid' }, rows.map(function(item) {
				return E('div', { 'class': 'zaudit-detail-item' }, [
					E('span', { 'class': 'zaudit-detail-label' }, item[0]),
					E('span', { 'class': 'zaudit-detail-val' + (item[2] ? ' is-mono' : '') }, item[1])
				]);
			})),
			E('div', { 'class': 'button-row', 'style': 'margin-top:14px;' }, [
				E('button', {
					'type': 'button',
					'class': 'btn cbi-button cbi-button-neutral',
					click: ui.hideModal
				}, '关闭')
			])
		], 'cbi-modal');
	},

	listSince: function() {
		return this.filterWindow > 0 ?
			Math.max(0, Math.floor(Date.now() / 1000) - Number(this.filterWindow)) : 0;
	},

	applyFilter: function(patch) {
		if (patch.mac !== undefined) this.filterMac = patch.mac;
		if (patch.proto !== undefined) this.filterProto = patch.proto;
		if (patch.action !== undefined) this.filterAction = patch.action;
		if (patch.q !== undefined) this.filterQuery = patch.q;
		if (patch.window !== undefined) this.filterWindow = patch.window;
		if (patch.sort !== undefined) this.filterSort = patch.sort;
		this.page = 1;
		this.refreshView(true);
	},

	switchTab: function(tab) {
		if (this.activeTab === tab)
			return;
		var hadTabFocus = !!(document.activeElement &&
			document.activeElement.getAttribute &&
			document.activeElement.getAttribute('role') === 'tab');
		this.activeTab = tab;
		if (tab === 'rules')
			this.ensureRulesDraft();
		this.refreshDomOnly();
		if (hadTabFocus && this.rootEl) {
			var nt = this.rootEl.querySelector('#zaudit-tab-' + tab);
			if (nt)
				nt.focus();
		}
		this.refreshView(true);
	},

	setPage: function(page) {
		page = Math.max(1, Math.round(Number(page) || 1));
		if (page === this.page)
			return;
		this.page = page;
		this.refreshView(true);
	},

	computeAlerts: function(data) {
		var st = data.status || {};
		var sid = resolveAuditSection(false);
		var uciEnabled = uci.get('zte_audit', sid, 'enabled') === '1';
		var alerts = [];
		if (this._lastError) {
			alerts.push({
				level: 'error',
				title: '审计状态获取失败',
				detail: String(this._lastError),
				actionLabel: '重试',
				action: L.bind(function() { this.refreshView(true); }, this)
			});
		}
		if (uciEnabled && !st.running) {
			alerts.push({
				level: 'warn',
				title: '配置已启用但审计守护进程未运行',
				detail: 'UCI 已开启审计，但 zte.audit 服务当前不可达；请点击右上角启用/停用按钮重新应用，或查看运行日志。',
				actionLabel: '查看日志',
				action: L.bind(function() { this.switchTab('rules'); }, this)
			});
		}
		if (!st.running)
			return alerts;
		if (!st.selftest_ok) {
			alerts.push({
				level: 'warn',
				title: 'QUIC RFC 9001 / 9369 双自检未就绪',
				detail: 'ARMv8-CE QUIC Initial 解密自检未通过，QUIC SNI 识别可能回退为 L4 记录。'
			});
		}
		if (Number(st.dropped_ring || 0) > 0) {
			alerts.push({
				level: 'warn',
				title: '内核审计环出现溢出丢弃',
				detail: '已丢弃 ' + fmtNum(st.dropped_ring) + ' 条记录，可适当提高记录上限或缩短聚合时间窗。'
			});
		}
		if (Number(st.quic_budget_skips || 0) > 0) {
			alerts.push({
				level: 'info',
				title: 'QUIC 解密达到速率预算',
				detail: '累计跳过 ' + fmtNum(st.quic_budget_skips) + ' 次 QUIC 首包解密，当前预算 ' + fmtNum(st.quic_budget_pps) + ' pps。'
			});
		}
		if (Number(st.drain_errors || 0) > 0) {
			alerts.push({
				level: 'error',
				title: '内核审计读取发生错误',
				detail: '累计 ' + fmtNum(st.drain_errors) + ' 次 ioctl 读取失败，详情见运行日志。',
				actionLabel: '查看日志',
				action: L.bind(function() { this.switchTab('rules'); }, this)
			});
		}
		if (Number(st.persist_errors || 0) > 0) {
			alerts.push({
				level: 'error',
				title: '持久化快照写入失败',
				detail: '累计失败 ' + fmtNum(st.persist_errors) + ' 次，请检查 /etc/zte-audit 存储空间与权限。',
				actionLabel: '查看日志',
				action: L.bind(function() { this.switchTab('rules'); }, this)
			});
		}
		if (Number(st.rule_alerts || 0) > 0) {
			alerts.push({
				level: 'warn',
				title: '审计规则已命中',
				detail: '规则累计命中 ' + fmtNum(st.rule_alerts) + ' 次，可前往规则与告警查看命中详情。',
				actionLabel: '查看规则',
				action: L.bind(function() { this.switchTab('rules'); }, this)
			});
		}
		if (Number(st.sqm_block_hits || 0) > 0) {
			alerts.push({
				level: 'info',
				title: '存在 SQM 策略阻断事件',
				detail: '累计 ' + fmtNum(st.sqm_block_hits) + ' 次 SQM 阻断命中，可在实时行为流中按动作筛选。',
				actionLabel: '筛选阻断',
				action: L.bind(function() { this.applyFilter({ action: 'SQM_BLOCK' }); }, this)
			});
		}
		return alerts;
	},

	renderOverviewTab: function(data) {
		var self = this;
		var st = data.status || {};
		var running = !!(st.running && st.enabled);

		if (!running) {
			return E('div', { 'class': 'zaudit-card' }, [
				E('div', { 'class': 'zaudit-card-head' }, [
					E('span', {}, '审计态势总览'),
					E('span', { 'class': 'zaudit-card-sub' }, '守护进程未运行')
				]),
				E('div', { 'class': 'zaudit-empty-state' }, [
					E('div', { 'class': 'zaudit-empty-title' }, 'NPU 行为审计当前未启用'),
					E('p', { 'class': 'zaudit-empty-desc' }, '开启右上角“一键启用 NPU 审计”后，这里会显示协议活动趋势、终端与域名排行以及规则命中态势。')
				])
			]);
		}

		var sum = data.summary || emptySummary();
		var windowSel = E('select', {
			'aria-label': '态势统计窗口',
			change: function(ev) {
				self.overviewWindow = Number(ev.target.value) || 0;
				self.refreshView(true);
			}
		}, OVERVIEW_WINDOWS.map(function(opt) {
			return E('option', {
				value: String(opt[0]),
				selected: Number(self.overviewWindow) === opt[0] ? 'selected' : null
			}, (opt[0] === 0 ? '全部记录' : '最近 ' + opt[1]));
		}));

		var metaText = '窗口 ' + overviewWindowLabel(sum.all_time ? 0 : sum.window_sec) +
			' · 聚合记录 ' + fmtNum(sum.records) + ' 条 · 命中 ' + fmtNum(sum.total_hits) +
			' 次 · 唯一域名 ' + fmtNum(sum.unique_domains) +
			' · 活跃终端 ' + fmtNum(sum.unique_clients);
		if (Number(sum.block_hits || 0) > 0)
			metaText += ' · SQM 阻断 ' + fmtNum(sum.block_hits) + ' 次';

		var bar = E('div', { 'class': 'zaudit-overview-bar' }, [
			E('div', { 'class': 'zaudit-overview-main' }, [
				E('div', { 'class': 'zaudit-overview-title' }, '审计态势总览'),
				E('div', { 'class': 'zaudit-overview-sub' }, metaText)
			]),
			E('label', { 'class': 'zaudit-overview-window' }, [
				E('span', {}, '统计窗口'),
				windowSel
			])
		]);

		var hasHits = Number(sum.total_hits || 0) > 0;
		var legendItems = CHART_SERIES.map(function(series) {
			return E('span', { 'class': 'zaudit-legend-item' }, [
				E('span', { 'class': 'zaudit-legend-swatch zaudit-bg-' + series.key }),
				E('span', {}, series.label)
			]);
		}).concat([
			E('span', { 'class': 'zaudit-legend-item' }, [
				E('span', { 'class': 'zaudit-legend-dotmark' }),
				E('span', {}, 'SQM 阻断')
			])
		]);

		var trendCard = E('div', { 'class': 'zaudit-card zaudit-chart-card zaudit-span-2' }, [
			E('div', { 'class': 'zaudit-card-head' }, [
				E('span', {}, '协议活动趋势'),
				E('span', { 'class': 'zaudit-card-sub' },
					'按时间桶聚合（每桶约 ' + fmtNum(Math.round(Number(sum.bucket_sec || 60) / 60 * 10) / 10) +
					' 分钟）· 悬停查看分项')
			]),
			E('div', { 'class': 'zaudit-chart' }, hasHits ?
				buildTrendSvg(sum) :
				'<div class="zaudit-chart-empty">当前统计窗口内暂无协议活动记录</div>'),
			E('div', { 'class': 'zaudit-legend' }, legendItems)
		]);

		var protoTotal = Number(sum.dns_hits || 0) + Number(sum.http_hits || 0) +
			Number(sum.tls_hits || 0) + Number(sum.quic_hits || 0) + Number(sum.l4_hits || 0);
		var protoRows = [
			[ 'DNS', 'dns_hits', 'zaudit-bg-dns' ],
			[ 'HTTP', 'http_hits', 'zaudit-bg-http' ],
			[ 'TLS', 'tls_hits', 'zaudit-bg-tls' ],
			[ 'QUIC', 'quic_hits', 'zaudit-bg-quic' ],
			[ 'L4', 'l4_hits', 'zaudit-bg-l4' ]
		];
		var donutLegend = E('div', { 'class': 'zaudit-donut-legend' }, protoRows.map(function(row) {
			var val = Number(sum[row[1]] || 0);
			var pct = protoTotal > 0 ? (val * 100 / protoTotal).toFixed(1) + '%' : '0.0%';

			return E('div', { 'class': 'zaudit-legend-row' }, [
				E('span', { 'class': 'zaudit-legend-swatch ' + row[2] }),
				E('span', { 'class': 'zaudit-legend-name' }, row[0]),
				E('span', { 'class': 'zaudit-legend-val' }, fmtNum(val)),
				E('span', { 'class': 'zaudit-legend-pct' }, pct)
			]);
		}));

		var donutCard = E('div', { 'class': 'zaudit-card' }, [
			E('div', { 'class': 'zaudit-card-head' }, [
				E('span', {}, '协议分布'),
				E('span', { 'class': 'zaudit-card-sub' }, '按命中次数占比')
			]),
			E('div', { 'class': 'zaudit-donut-wrap' }, [
				E('div', { 'class': 'zaudit-donut-chart' }, buildDonutSvg(sum)),
				donutLegend
			])
		]);

		var domains = sum.top_domains || [];
		var maxDomHits = 1;

		domains.forEach(function(d) {
			if (Number(d.hits || 0) > maxDomHits)
				maxDomHits = Number(d.hits);
		});
		var domainRows = domains.length ? domains.map(function(d, idx) {
			var pct = Math.max(3, Math.round(Number(d.hits || 0) * 100 / maxDomHits));

			return E('div', { 'class': 'zaudit-rank-row' }, [
				E('span', { 'class': 'zaudit-rank-idx' }, String(idx + 1)),
				E('div', { 'class': 'zaudit-rank-main' }, [
					E('div', { 'class': 'zaudit-rank-top' }, [
						E('button', {
							'type': 'button',
							'class': 'zaudit-linkbtn zaudit-rank-label',
							click: function() {
								self.activeTab = 'stream';
								self.filterWindow = self.overviewWindow;
								self.applyFilter({ q: d.host });
							}
						}, d.host),
						E('span', { 'class': 'zaudit-rank-val' },
							fmtNum(d.hits) + (Number(d.block || 0) > 0 ? ' · 阻断 ' + fmtNum(d.block) : ''))
					]),
					E('div', { 'class': 'zaudit-bar-track' }, [
						E('span', { 'class': 'zaudit-bar-fill zaudit-bar-fill-domain', style: 'width:' + pct + '%;' })
					])
				])
			]);
		}) : [ E('div', { 'class': 'zaudit-empty-inline' }, '当前窗口暂无域名或 SNI 记录。') ];

		var domainCard = E('div', { 'class': 'zaudit-card' }, [
			E('div', { 'class': 'zaudit-card-head' }, [
				E('span', {}, '热门域名 / SNI'),
				E('span', { 'class': 'zaudit-card-sub' }, 'Top ' + domains.length + ' · 点击查看行为流')
			]),
			E('div', { 'class': 'zaudit-rank-list' }, domainRows)
		]);

		var clients = sum.top_clients || [];
		var maxCliHits = 1;

		clients.forEach(function(c) {
			if (Number(c.hits || 0) > maxCliHits)
				maxCliHits = Number(c.hits);
		});
		var clientRows = clients.length ? clients.map(function(c, idx) {
			var pct = Math.max(3, Math.round(Number(c.hits || 0) * 100 / maxCliHits));
			var label = c.hostname ? c.hostname : (c.mac || '-');

			return E('div', { 'class': 'zaudit-rank-row' }, [
				E('span', { 'class': 'zaudit-rank-idx' }, String(idx + 1)),
				E('div', { 'class': 'zaudit-rank-main' }, [
					E('div', { 'class': 'zaudit-rank-top' }, [
						E('button', {
							'type': 'button',
							'class': 'zaudit-linkbtn zaudit-rank-label',
							click: function() {
								self.activeTab = 'stream';
								self.filterWindow = self.overviewWindow;
								self.applyFilter({ mac: c.mac });
							}
						}, label),
						E('span', { 'class': 'zaudit-rank-sub' }, c.mac || ''),
						E('span', { 'class': 'zaudit-rank-val' },
							fmtNum(c.hits) + (Number(c.block || 0) > 0 ? ' · 阻断 ' + fmtNum(c.block) : ''))
					]),
					E('div', { 'class': 'zaudit-bar-track' }, [
						E('span', { 'class': 'zaudit-bar-fill zaudit-bar-fill-client', style: 'width:' + pct + '%;' })
					])
				])
			]);
		}) : [ E('div', { 'class': 'zaudit-empty-inline' }, '当前窗口暂无活跃终端记录。') ];

		var clientCard = E('div', { 'class': 'zaudit-card' }, [
			E('div', { 'class': 'zaudit-card-head' }, [
				E('span', {}, '活跃终端排行'),
				E('span', { 'class': 'zaudit-card-sub' }, 'Top ' + clients.length + ' · 点击查看终端行为')
			]),
			E('div', { 'class': 'zaudit-rank-list' }, clientRows)
		]);

		var topRules = sum.top_rules || [];
		var ruleRows = topRules.length ? topRules.map(function(r, idx) {
			return E('div', { 'class': 'zaudit-rank-row' }, [
				E('span', { 'class': 'zaudit-rank-idx' }, String(idx + 1)),
				E('div', { 'class': 'zaudit-rank-main' }, [
					E('div', { 'class': 'zaudit-rank-top' }, [
						E('button', {
							'type': 'button',
							'class': 'zaudit-linkbtn zaudit-rank-label',
							click: function() { self.switchTab('rules'); }
						}, r.name || r.id || '-'),
						E('span', { 'class': ruleSeverityClass(r.severity) }, ruleSeverityLabel(r.severity)),
						E('span', { 'class': 'zaudit-rank-val' }, '命中 ' + fmtNum(r.hits))
					]),
					E('div', { 'class': 'zaudit-rank-sub monospace-line' },
						(r.last_target ? '最近目标: ' + r.last_target + ' · ' : '') +
						(r.last_ts ? fmtTime(r.last_ts) : ''))
				])
			]);
		}) : [ E('div', { 'class': 'zaudit-empty-inline' }, '当前暂无规则命中（可在“规则与告警”中配置关注规则）。') ];

		var ruleCard = E('div', { 'class': 'zaudit-card' }, [
			E('div', { 'class': 'zaudit-card-head' }, [
				E('span', {}, '规则命中态势'),
				E('span', { 'class': 'zaudit-card-sub' },
					'启用 ' + fmtNum(sum.rules_enabled || 0) + ' 条 · 累计命中 ' + fmtNum(sum.rule_hits || 0) + ' 次')
			]),
			E('div', { 'class': 'zaudit-rank-list' }, ruleRows)
		]);

		return E('div', { 'class': 'zaudit-stack' }, [
			bar,
			trendCard,
			E('div', { 'class': 'zaudit-overview-grid' }, [ donutCard, domainCard, clientCard, ruleCard ])
		]);
	},

	renderStreamTab: function(data) {
		var self = this;
		var recs = (data.list && data.list.records) || [];
		var total = Number((data.list && data.list.total_matched) || 0);
		var clients = (data.clients && data.clients.clients) || [];
		var running = !!(data.status && data.status.running && data.status.enabled);
		var maxPage = Math.max(1, Math.ceil(total / this.pageSize));
		if (this.page > maxPage && total > 0)
			this.page = maxPage;
		var offset = (this.page - 1) * this.pageSize;

		var macSelect = E('select', {
			'aria-label': '按终端筛选',
			change: function(ev) {
				self.applyFilter({ mac: ev.target.value });
			}
		}, [ E('option', { value: '' }, '全部终端 (' + clients.length + ')') ].concat(
			clients.map(function(c) {
				var label = (c.hostname ? c.hostname + ' (' + c.last_ip + ')' : c.last_ip + ' [' + c.mac + ']');
				return E('option', {
					value: c.mac,
					selected: self.filterMac === c.mac ? 'selected' : null
				}, label);
			})
		));

		var protoSelect = E('select', {
			'aria-label': '按协议筛选',
			change: function(ev) {
				self.applyFilter({ proto: ev.target.value });
			}
		}, [
			[ '', '全部协议' ],
			[ 'QUIC', 'QUIC v1/v2 (HTTP/3)' ],
			[ 'TLS', 'TLS 1.2/1.3 (HTTPS)' ],
			[ 'HTTP', 'HTTP 明文' ],
			[ 'DNS', 'DNS 域名查询' ],
			[ 'L4', '其他 L4 连接' ]
		].map(function(opt) {
			return E('option', {
				value: opt[0],
				selected: self.filterProto === opt[0] ? 'selected' : null
			}, opt[1]);
		}));

		var actSelect = E('select', {
			'aria-label': '按动作筛选',
			change: function(ev) {
				self.applyFilter({ action: ev.target.value });
			}
		}, [
			[ '', '全部动作' ],
			[ 'ALLOW', '已放行 (NPU 卸载)' ],
			[ 'SQM_BLOCK', 'SQM 策略阻断' ]
		].map(function(opt) {
			return E('option', {
				value: opt[0],
				selected: self.filterAction === opt[0] ? 'selected' : null
			}, opt[1]);
		}));

		var windowSelect = E('select', {
			'aria-label': '按时间范围筛选',
			change: function(ev) {
				self.applyFilter({ window: Number(ev.target.value) || 0 });
			}
		}, FILTER_WINDOWS.map(function(opt) {
			return E('option', {
				value: String(opt[0]),
				selected: Number(self.filterWindow) === opt[0] ? 'selected' : null
			}, opt[1]);
		}));

		var sortSelect = E('select', {
			'aria-label': '排序方式',
			change: function(ev) {
				self.applyFilter({ sort: ev.target.value });
			}
		}, SORT_OPTIONS.map(function(opt) {
			return E('option', {
				value: opt[0],
				selected: self.filterSort === opt[0] ? 'selected' : null
			}, opt[1]);
		}));

		var searchInput = E('input', {
			type: 'text',
			'aria-label': '搜索域名、IP、终端名或 MAC',
			placeholder: '搜索域名 / IP / 终端名 / MAC...',
			value: this.filterQuery,
			keydown: function(ev) {
				if (ev.key === 'Enter') {
					self.applyFilter({ q: ev.target.value.trim() });
				}
			}
		});

		var pageSizeSelect = E('select', {
			'aria-label': '每页条数',
			change: function(ev) {
				self.pageSize = Number(ev.target.value) || 100;
				self.page = 1;
				self.refreshView(true);
			}
		}, PAGE_SIZES.map(function(n) {
			return E('option', {
				value: String(n),
				selected: self.pageSize === n ? 'selected' : null
			}, '每页 ' + n + ' 条');
		}));

		var activeFilters = [];
		if (this.filterMac) activeFilters.push('终端 ' + this.filterMac);
		if (this.filterProto) activeFilters.push('协议 ' + this.filterProto);
		if (this.filterAction) activeFilters.push('动作 ' + this.filterAction);
		if (this.filterQuery) activeFilters.push('关键词 “' + this.filterQuery + '”');
		if (Number(this.filterWindow) > 0) activeFilters.push('时间 ' + windowLabel(this.filterWindow));
		if (this.filterSort && this.filterSort !== 'time_desc') {
			var sortLabel = this.filterSort;
			SORT_OPTIONS.forEach(function(o) {
				if (o[0] === self.filterSort)
					sortLabel = o[1];
			});
			activeFilters.push('排序 ' + sortLabel);
		}

		var toolbar = E('div', { 'class': 'zaudit-toolbar' }, [
			macSelect,
			protoSelect,
			actSelect,
			windowSelect,
			sortSelect,
			searchInput,
			E('button', {
				'type': 'button',
				'class': 'cbi-button cbi-button-action',
				click: function() {
					self.applyFilter({ q: searchInput.value.trim() });
				}
			}, '筛选'),
			E('button', {
				'type': 'button',
				'class': 'cbi-button zaudit-btn-ghost',
				click: function() {
					self.filterMac = '';
					self.filterProto = '';
					self.filterAction = '';
					self.filterQuery = '';
					self.filterWindow = 0;
					self.filterSort = 'time_desc';
					self.page = 1;
					self.refreshView(true);
				}
			}, '重置'),
			pageSizeSelect,
			E('button', {
				'type': 'button',
				'class': 'cbi-button zaudit-btn-ghost',
				click: function(ev) {
					self.exportCsv(ev.currentTarget);
				}
			}, '导出 CSV'),
			E('button', {
				'type': 'button',
				'class': 'cbi-button cbi-button-remove',
				click: function() {
					ui.showModal('确认清空行为审计记录', [
						E('p', {}, '确认清空当前内存、内核环与持久化快照中的全部 NPU 行为审计记录及规则命中统计吗？此操作不可撤销。'),
						E('div', { 'class': 'button-row' }, [
							E('button', {
								'type': 'button',
								'class': 'btn cbi-button cbi-button-neutral',
								'click': ui.hideModal
							}, '取消'),
							E('button', {
								'type': 'button',
								'class': 'btn cbi-button cbi-button-negative',
								'click': function() {
									ui.hideModal();
									L.resolveDefault(callAuditClear(), null).then(function() {
										ui.addTimeLimitedNotification(null, E('p', '审计记录已清空。'), 2500, 'notice');
										self.page = 1;
										self.refreshView(true);
									}).catch(function(err) {
										ui.addNotification(null, E('p', '清空失败: ' + ((err && err.message) ? err.message : String(err))), 'danger');
									});
								}
							}, '确认清空')
						])
					], 'cbi-modal');
				}
			}, '清空记录')
		]);

		var rows = recs.length ? recs.map(function(r) {
			var tags = [ E('span', { 'class': protoBadgeClass(r.proto) }, r.proto || r.l4) ];
			var appBadge = self.lookupAppBadge(r.app_id, r.cat_id);
			if (r.action === 'SQM_BLOCK')
				tags.push(E('span', { 'class': 'zaudit-badge zaudit-b-blk' }, 'SQM 阻断'));
			if (appBadge)
				tags.push(E('span', { 'class': 'zaudit-badge zaudit-b-tag' }, appBadge));
			if (r.ech)
				tags.push(E('span', { 'class': 'zaudit-badge zaudit-b-tag' }, 'ECH'));
			if (r.pq_2pkt)
				tags.push(E('span', { 'class': 'zaudit-badge zaudit-b-tag' }, 'PQ-2包'));
			var auxText = auxLabel(r.proto, r.aux);
			if (auxText)
				tags.push(E('span', { 'class': 'zaudit-badge zaudit-b-l4' }, auxText));

			var targetText = r.host || (r.peer_ip + ':' + r.peer_port);
			var extraText = r.extra ? (' (' + r.extra + ')') : '';
			var clientLabel = r.hostname ? (r.hostname + ' · ' + r.lan_ip) : r.lan_ip;

			return E('tr', {
				'class': 'zaudit-row-click',
				tabindex: '0',
				click: function(ev) {
					if (ev.target.closest && ev.target.closest('button'))
						return;
					self.openRecordDetail(r);
				},
				keydown: function(ev) {
					if (ev.key === 'Enter' || ev.key === ' ') {
						ev.preventDefault();
						self.openRecordDetail(r);
					}
				}
			}, [
				E('td', {}, fmtTime(r.ts)),
				E('td', {}, [
					E('button', {
						'type': 'button',
						'class': r.mac && r.mac !== '-' ? 'zaudit-linkbtn' : '',
						click: function(ev) {
							ev.stopPropagation();
							if (r.mac && r.mac !== '-')
								self.applyFilter({ mac: r.mac });
						}
					}, clientLabel),
					E('div', { 'class': 'zaudit-cell-sub' }, r.mac || '-')
				]),
				E('td', {}, E('div', { 'class': 'zaudit-badges' }, tags)),
				E('td', { 'class': 'host-col' }, nonNull([
					E('button', {
						'type': 'button',
						'class': 'zaudit-linkbtn zaudit-hostbtn',
						click: function(ev) {
							ev.stopPropagation();
							if (r.host)
								self.applyFilter({ q: r.host });
						}
					}, targetText),
					extraText ? E('span', { 'class': 'zaudit-cell-extra' }, extraText) : null
				])),
				E('td', { 'class': 'zaudit-mono' }, (r.peer_ip || '-') + ':' + (r.peer_port || 0)),
				E('td', { 'class': 'num-col' }, r.hits > 1 ? ('×' + fmtNum(r.hits)) : '1'),
				E('td', { 'class': 'zaudit-actions-col' }, [
					E('button', {
						'type': 'button',
						'class': 'zaudit-mini-btn',
						click: function(ev) {
							ev.stopPropagation();
							self.openRecordDetail(r);
						}
					}, '详情')
				])
			]);
		}) : [
			E('tr', {}, [
				E('td', { colspan: 7, 'class': 'zaudit-empty' },
				  !running ? 'NPU 行为审计当前处于关闭待机状态，开启后新建连接的首包会被实时捕获。'
				  : (activeFilters.length ? '没有符合当前筛选条件的连接行为记录。' : '暂无连接行为记录（新连接建立首包时实时捕获）。'))
			])
		];

		var pager = total > 0 ? E('div', { 'class': 'zaudit-pager' }, [
			E('div', { 'class': 'zaudit-pager-info' },
				'匹配 ' + fmtNum(total) + ' 条 · 第 ' + (offset + 1) + '–' + (offset + recs.length) + ' 条 · 第 ' + this.page + ' / ' + maxPage + ' 页'),
			E('div', { 'class': 'zaudit-pager-btns' }, [
				E('button', {
					'type': 'button',
					'class': 'cbi-button zaudit-btn-ghost',
					disabled: this.page <= 1 ? 'disabled' : null,
					click: function() { self.setPage(self.page - 1); }
				}, '上一页'),
				E('button', {
					'type': 'button',
					'class': 'cbi-button zaudit-btn-ghost',
					disabled: this.page >= maxPage ? 'disabled' : null,
					click: function() { self.setPage(self.page + 1); }
				}, '下一页')
			])
		]) : null;

		return E('div', { 'class': 'zaudit-card' }, nonNull([
			toolbar,
			activeFilters.length ? E('div', { 'class': 'zaudit-filter-chips' }, [
				E('span', { 'class': 'zaudit-chips-label' }, '当前筛选'),
				E('span', { 'class': 'zaudit-chip' }, activeFilters.join(' · '))
			]) : null,
			E('div', { 'class': 'zaudit-table-wrap' }, [
				E('table', { 'class': 'zaudit-table' }, [
					E('thead', {}, [
						E('tr', {}, [
							E('th', { scope: 'col' }, '最近时间'),
							E('th', { scope: 'col' }, '局域网终端'),
							E('th', { scope: 'col' }, '协议 / 特征'),
							E('th', { scope: 'col' }, '访问域名 / SNI / URI'),
							E('th', { scope: 'col' }, '远端地址'),
							E('th', { scope: 'col', 'class': 'num-col' }, '聚合次数'),
							E('th', { scope: 'col', 'class': 'zaudit-actions-col' }, '操作')
						])
					]),
					E('tbody', {}, rows)
				])
			]),
			pager,
			E('div', { 'class': 'zaudit-hint' }, '点击任意行查看完整字段；点击终端、域名或“详情”可快速筛选或展开。')
		]));
	},

	renderClientsTab: function(data) {
		var self = this;
		var list = (data.clients && data.clients.clients) || [];
		var rows = list.length ? list.map(function(c) {
			return E('tr', {}, [
				E('td', {}, [
					E('button', {
						'type': 'button',
						'class': 'zaudit-linkbtn',
						click: function() {
							self.activeTab = 'stream';
							self.filterMac = c.mac;
							self.page = 1;
							self.refreshView(true);
						}
					}, c.hostname || c.last_ip),
					E('div', { 'class': 'zaudit-cell-sub' }, c.mac + ' · ' + c.last_ip)
				]),
				E('td', { 'class': 'num-col zaudit-strong' }, fmtNum(c.total_hits)),
				E('td', { 'class': 'num-col' }, fmtNum(c.quic_hits)),
				E('td', { 'class': 'num-col' }, fmtNum(c.web_hits)),
				E('td', { 'class': 'num-col' }, fmtNum(c.dns_hits)),
				E('td', { 'class': 'num-col' + (Number(c.block_hits || 0) > 0 ? ' zaudit-bad-text' : '') }, fmtNum(c.block_hits)),
				E('td', { 'class': 'host-col' }, c.top_host || '-'),
				E('td', {}, fmtTime(c.last_ts))
			]);
		}) : [
			E('tr', {}, [ E('td', { colspan: 8, 'class': 'zaudit-empty' }, '暂无活跃终端审计画像（需先有流量进入审计引擎）。') ])
		];

		return E('div', { 'class': 'zaudit-card' }, [
			E('div', { 'class': 'zaudit-card-head' }, [
				E('span', {}, '活跃终端画像'),
				E('span', { 'class': 'zaudit-card-sub' }, '共 ' + fmtNum(list.length) + ' 个终端 · 点击终端查看该终端行为明细')
			]),
			E('div', { 'class': 'zaudit-table-wrap' }, [
				E('table', { 'class': 'zaudit-table' }, [
					E('thead', {}, [
						E('tr', {}, [
							E('th', { scope: 'col' }, '终端 (点击查看明细)'),
							E('th', { scope: 'col', 'class': 'num-col' }, '总行为数'),
							E('th', { scope: 'col', 'class': 'num-col' }, 'QUIC (HTTP/3)'),
							E('th', { scope: 'col', 'class': 'num-col' }, 'TLS / HTTP'),
							E('th', { scope: 'col', 'class': 'num-col' }, 'DNS 查询'),
							E('th', { scope: 'col', 'class': 'num-col' }, 'SQM 阻断'),
							E('th', { scope: 'col' }, '最近访问域名'),
							E('th', { scope: 'col' }, '最后活跃')
						])
					]),
					E('tbody', {}, rows)
				])
			])
		]);
	},

	renderDomainsTab: function(data) {
		var self = this;
		var list = (data.domains && data.domains.domains) || [];
		var rows = list.length ? list.map(function(d, idx) {
			return E('tr', {}, [
				E('td', { 'class': 'num-col' }, String(idx + 1)),
				E('td', { 'class': 'host-col' }, [
					E('button', {
						'type': 'button',
						'class': 'zaudit-linkbtn zaudit-hostbtn',
						click: function() {
							self.activeTab = 'stream';
							self.filterQuery = d.host;
							self.page = 1;
							self.refreshView(true);
						}
					}, d.host)
				]),
				E('td', { 'class': 'num-col zaudit-strong' }, fmtNum(d.hits)),
				E('td', { 'class': 'num-col' }, fmtNum(d.quic_hits)),
				E('td', { 'class': 'num-col' }, fmtNum(d.tls_hits)),
				E('td', { 'class': 'num-col' }, fmtNum(d.dns_hits)),
				E('td', { 'class': 'num-col' + (Number(d.block_hits || 0) > 0 ? ' zaudit-bad-text' : '') }, fmtNum(d.block_hits)),
				E('td', {}, fmtTime(d.last_ts))
			]);
		}) : [
			E('tr', {}, [ E('td', { colspan: 8, 'class': 'zaudit-empty' }, '暂无域名统计数据。') ])
		];

		return E('div', { 'class': 'zaudit-card' }, [
			E('div', { 'class': 'zaudit-card-head' }, [
				E('span', {}, '热门域名 / SNI 排行'),
				E('span', { 'class': 'zaudit-card-sub' }, 'Top ' + fmtNum(list.length) + '（最多 64 条）· 点击域名查看行为明细')
			]),
			E('div', { 'class': 'zaudit-table-wrap' }, [
				E('table', { 'class': 'zaudit-table' }, [
					E('thead', {}, [
						E('tr', {}, [
							E('th', { scope: 'col', 'class': 'num-col' }, '#'),
							E('th', { scope: 'col' }, '域名 / SNI'),
							E('th', { scope: 'col', 'class': 'num-col' }, '总命中'),
							E('th', { scope: 'col', 'class': 'num-col' }, 'QUIC v1/v2'),
							E('th', { scope: 'col', 'class': 'num-col' }, 'TLS / HTTP'),
							E('th', { scope: 'col', 'class': 'num-col' }, 'DNS'),
							E('th', { scope: 'col', 'class': 'num-col' }, '阻断'),
							E('th', { scope: 'col' }, '最近访问')
						])
					]),
					E('tbody', {}, rows)
				])
			])
		]);
	},

	renderRulesStats: function(st, rulesData, draft) {
		var self = this;
		var byId = {};
		((rulesData && rulesData.rules) || []).forEach(function(r) {
			if (r.id)
				byId[r.id] = r;
		});
		var statsRows = [];
		((rulesData && rulesData.rules) || []).forEach(function(r) {
			var macBtn = r.last_mac && r.last_mac !== '-' ? r.last_mac : '';
			statsRows.push(E('tr', {}, [
				E('td', {}, [
					E('span', { 'class': 'zaudit-rule-name' }, r.name || r.id || '-'),
					E('span', { 'class': ruleSeverityClass(r.severity) }, ruleSeverityLabel(r.severity))
				]),
				E('td', { 'class': 'zaudit-mono' }, ruleFieldLabel(r.field) + ' / ' +
					(r.field === 'port' ? '精确' : ruleMatchLabel(r.match)) + ' / ' + (r.value || '')),
				E('td', { 'class': 'num-col' }, fmtNum(r.hits)),
				E('td', { 'class': !r.valid ? 'zaudit-bad-text' : '' }, r.last_target || r.error || '-'),
				E('td', { 'class': 'zaudit-mono' }, macBtn || '-'),
				E('td', {}, fmtTime(r.last_ts))
			]));
		});
		if (!statsRows.length)
			statsRows.push(E('tr', {}, [ E('td', { colspan: 6, 'class': 'zaudit-empty' }, '暂无规则命中统计（规则命中后会在此展示最近命中详情）。') ]));

		return E('div', { 'class': 'zaudit-card' }, [
			E('div', { 'class': 'zaudit-card-head' }, [
				E('span', {}, '规则命中与异常追踪'),
				E('span', { 'class': 'zaudit-card-sub' },
					'引擎加载 ' + fmtNum((rulesData && rulesData.total) || 0) + ' 条 · 启用 ' +
					fmtNum((rulesData && rulesData.enabled) || 0) + ' 条 · 无效 ' +
					fmtNum((rulesData && rulesData.invalid) || 0) + ' 条 · 累计命中 ' +
					fmtNum((rulesData && rulesData.total_hits) || 0) + ' 次')
			]),
			E('div', { 'class': 'zaudit-table-wrap' }, [
				E('table', { 'class': 'zaudit-table' }, [
					E('thead', {}, [
						E('tr', {}, [
							E('th', { scope: 'col' }, '规则'),
							E('th', { scope: 'col' }, '匹配条件'),
							E('th', { scope: 'col', 'class': 'num-col' }, '命中'),
							E('th', { scope: 'col' }, '最近命中 / 错误'),
							E('th', { scope: 'col' }, '最近终端'),
							E('th', { scope: 'col' }, '最近命中时间')
						])
					]),
					E('tbody', {}, statsRows)
				])
			]),
			E('div', { 'class': 'zaudit-hint' }, '规则在守护进程启动或重载时编译；无效规则会保留在配置中并在上方标出错误，不参与命中统计。开启持久化时，命中统计写入 /etc/zte-audit/rules.zba，重启后按规则 ID 恢复。')
		]);
	},

	renderRulesEditor: function() {
		var self = this;
		var list = this.ensureRulesDraft();
		var rulesData = (this.lastData && this.lastData.rules) || { rules: [], total: 0, enabled: 0, invalid: 0, total_hits: 0 };
		var statsById = {};
		(rulesData.rules || []).forEach(function(r) { if (r.id) statsById[r.id] = r; });

		var errorEls = {};
		var dirtyBadge = E('span', { 'class': 'zaudit-dirty-badge' }, '');
		var saveBtn = E('button', {
			'type': 'button',
			'class': 'cbi-button cbi-button-apply',
			click: function() { self.saveRules(); }
		}, '保存并下发规则');
		var addBtn = E('button', {
			'type': 'button',
			'class': 'cbi-button zaudit-btn-ghost',
			click: function() { self.addRule(); }
		}, '添加规则');
		var resetBtn = E('button', {
			'type': 'button',
			'class': 'cbi-button zaudit-btn-ghost',
			click: function() {
				self._rulesDraft = null;
				self._rulesRemoved = [];
				self.refreshDomOnly();
			}
		}, '还原已保存');

		var syncChrome = function() {
			var dirty = self.rulesDirty();
			var invalidCount = 0;
			list.forEach(function(r) {
				if (Object.keys(validateRuleEntry(r)).length)
					invalidCount++;
			});
			dirtyBadge.textContent = self._saving ? '正在保存…' : (dirty ? '有未保存更改' : '已与配置同步');
			dirtyBadge.className = 'zaudit-dirty-badge' + (dirty ? ' is-dirty' : '');
			saveBtn.disabled = !!self._saving || !dirty || invalidCount > 0;
			resetBtn.disabled = !!self._saving || !dirty;
			addBtn.disabled = !!self._saving || list.length >= MAX_RULES;
			if (self._saving) {
				saveBtn.textContent = '保存中…';
				saveBtn.disabled = true;
			} else {
				saveBtn.textContent = '保存并下发规则';
			}
		};

		var rowCards = list.map(function(r, idx) {
			var errEl = E('div', { 'class': 'zaudit-field-error', 'data-rule-error': String(idx) }, '');
			errorEls[r._key] = errEl;
			var stats = r.id ? statsById[r.id] : null;

			var enabledCb = E('input', {
				type: 'checkbox',
				checked: r.enabled ? 'checked' : null,
				change: function(ev) {
					r.enabled = ev.target.checked;
					syncChrome();
				}
			});
			var nameIn = E('input', {
				type: 'text',
				value: r.name || '',
				placeholder: '规则名称',
				maxlength: '31',
				input: function(ev) {
					r.name = ev.target.value;
					syncRuleError(r, idx);
					syncChrome();
				}
			});
			var fieldSel = E('select', {
				change: function(ev) {
					r.field = ev.target.value;
					r.match = (r.field === 'port') ? 'exact' : r.match;
					self.refreshDomOnly();
				}
			}, RULE_FIELDS.map(function(opt) {
				return E('option', {
					value: opt[0],
					selected: r.field === opt[0] ? 'selected' : null
				}, opt[1]);
			}));
			var matchSel = E('select', {
				disabled: r.field === 'port' ? 'disabled' : null,
				change: function(ev) {
					r.match = ev.target.value;
					syncRuleError(r, idx);
					syncChrome();
				}
			}, RULE_MATCHES.map(function(opt) {
				return E('option', {
					value: opt[0],
					selected: (r.field === 'port' ? 'exact' : r.match) === opt[0] ? 'selected' : null
				}, opt[1]);
			}));
			var valueIn = E('input', {
				type: 'text',
				value: r.value || '',
				placeholder: r.field === 'port' ? '1–65535' : (r.field === 'mac' ? 'AA:BB:CC:DD:EE:FF' : '匹配值'),
				maxlength: '127',
				input: function(ev) {
					r.value = ev.target.value;
					syncRuleError(r, idx);
					syncChrome();
				}
			});
			var sevSel = E('select', {
				change: function(ev) {
					r.severity = ev.target.value;
					syncChrome();
				}
			}, RULE_SEVERITIES.map(function(opt) {
				return E('option', {
					value: opt[0],
					selected: (r.severity || 'warn') === opt[0] ? 'selected' : null
				}, opt[1]);
			}));
			var statChip = stats ? E('div', { 'class': 'zaudit-rule-stat' }, nonNull([
				E('span', { 'class': 'zaudit-badge ' + (Number(stats.hits) > 0 ? 'zaudit-b-tag' : 'zaudit-b-l4') }, '命中 ' + fmtNum(stats.hits)),
				stats.last_ts ? E('span', { 'class': 'zaudit-rule-stat-text' }, '最近 ' + fmtTime(stats.last_ts) + (stats.last_target ? ' · ' + stats.last_target : '')) : null,
				stats.last_mac && stats.last_mac !== '-' ? E('span', { 'class': 'zaudit-mono zaudit-rule-stat-text' }, stats.last_mac) : null
			])) : null;
			if (stats && !stats.valid && stats.error)
				errEl.textContent = stats.error;

			return E('div', { 'class': 'zaudit-rule-card' }, nonNull([
				E('div', { 'class': 'zaudit-rule-top' }, [
					E('label', { 'class': 'zaudit-rule-enable' }, [
						enabledCb,
						E('span', {}, '启用')
					]),
					E('span', { 'class': 'zaudit-rule-idx' }, '#' + (idx + 1)),
					nameIn,
					E('button', {
						'type': 'button',
						'class': 'zaudit-mini-btn zaudit-mini-danger',
						click: function() { self.removeRule(idx); }
					}, '删除')
				]),
				E('div', { 'class': 'zaudit-rule-grid' }, [
					E('label', { 'class': 'zaudit-rule-field' }, [ E('span', {}, '匹配字段'), fieldSel ]),
					E('label', { 'class': 'zaudit-rule-field' }, [ E('span', {}, '匹配方式'), matchSel ]),
					E('label', { 'class': 'zaudit-rule-field zaudit-rule-value' }, [ E('span', {}, '匹配值'), valueIn ]),
					E('label', { 'class': 'zaudit-rule-field' }, [ E('span', {}, '级别'), sevSel ])
				]),
				errEl,
				statChip
			]));
		});

		var syncRuleError = function(r, idx) {
			var errs = validateRuleEntry(r);
			var el = errorEls[r._key];
			if (el) {
				var msgs = Object.keys(errs).map(function(k) { return errs[k]; });
				el.textContent = msgs.join('；');
				el.classList.toggle('is-visible', msgs.length > 0);
			}
			return errs;
		};
		/* first render validation errors */
		list.forEach(function(r, idx) { syncRuleError(r, idx); });
		syncChrome();

		return E('div', { 'class': 'zaudit-card' }, [
			E('div', { 'class': 'zaudit-card-head' }, [
				E('span', {}, '规则配置（被动匹配，不修改或阻断流量）'),
				dirtyBadge
			]),
			E('div', { 'class': 'zaudit-hint' },
				'最多 ' + MAX_RULES + ' 条规则；支持按域名/SNI、扩展信息、IP、MAC、协议、动作与端口做包含/精确/前缀/后缀匹配。匹配命中后计入规则告警并写入运行追踪日志（同规则 60 秒内合并日志防止刷屏）。'),
			rowCards.length ? E('div', { 'class': 'zaudit-rule-list' }, rowCards) :
				E('div', { 'class': 'zaudit-empty-inline' }, '尚未配置规则。点击“添加规则”创建关注域名、阻断动作或特定终端告警。'),
			E('div', { 'class': 'zaudit-form-actions' }, [
				E('div', { 'class': 'zaudit-form-actions-left' }, [
					addBtn,
					resetBtn
				]),
				saveBtn
			])
		]);
	},

	renderLogsSection: function(data) {
		var self = this;
		var logs = (data.logs && data.logs.logs) || [];
		var rendered = logs.map(function(le) {
			var lv = le.level || 'info';
			return E('tr', {}, [
				E('td', { 'class': 'zaudit-mono' }, fmtTime(le.ts)),
				E('td', {}, E('span', { 'class': 'zaudit-log-level is-' + lv }, lv.toUpperCase())),
				E('td', { 'class': 'zaudit-log-msg' }, le.msg || '')
			]);
		});
		if (!rendered.length)
			rendered.push(E('tr', {}, [ E('td', { colspan: 3, 'class': 'zaudit-empty' }, '暂无运行追踪日志。') ]));

		return E('div', { 'class': 'zaudit-card' }, [
			E('div', { 'class': 'zaudit-card-head' }, [
				E('span', {}, '运行日志与追踪'),
				E('span', { 'class': 'zaudit-card-sub' },
					'最近 ' + fmtNum(logs.length) + ' 条 / 保留上限 64 条' +
					((data.logs && data.logs.total) ? ' · 启动以来共 ' + fmtNum(data.logs.total) + ' 条' : ''))
			]),
			E('div', { 'class': 'zaudit-table-wrap' }, [
				E('table', { 'class': 'zaudit-table zaudit-log-table' }, [
					E('thead', {}, [
						E('tr', {}, [
							E('th', { scope: 'col' }, '时间'),
							E('th', { scope: 'col' }, '级别'),
							E('th', { scope: 'col' }, '事件')
						])
					]),
					E('tbody', {}, rendered)
				])
			]),
			E('div', { 'class': 'zaudit-hint' }, '同时输出到系统日志（logread | grep zte-auditd）；包含启动、配置重载、持久化、读取错误与规则命中等低频追踪事件。')
		]);
	},

	renderRulesTab: function(data) {
		return E('div', { 'class': 'zaudit-stack' }, [
			this.renderRulesStats(data.status, data.rules || {}, null),
			this.renderRulesEditor(),
			this.renderLogsSection(data)
		]);
	},

	renderSettingsTab: function() {
		var self = this;
		var draft = this.ensureDraft();

		var fieldRefs = {};
		var errorEls = {};
		var dirtyBadge = E('span', { 'class': 'zaudit-dirty-badge' }, '');
		var saveBtn = E('button', {
			'type': 'button',
			'class': 'cbi-button cbi-button-apply',
			click: function() {
				var errors = self.validateSettingsDraft();
				if (Object.keys(errors).length) {
					sync();
					ui.addNotification(null, E('p', '设置校验失败，请修正标红字段后再保存。'), 'danger');
					return;
				}
				self.saveSettings(self.settingsFromDraft());
			}
		}, '保存并应用');
		var resetBtn = E('button', {
			'type': 'button',
			'class': 'cbi-button zaudit-btn-ghost',
			click: function() {
				self.resetDraftFromUci();
				draft = self._draft;
				renderDraftValues();
				sync();
			}
		}, '还原已保存');
		var defaultsBtn = E('button', {
			'type': 'button',
			'class': 'cbi-button zaudit-btn-ghost',
			click: function() {
				var curEnabled = !!self._draft.enabled;
				self._draft = self.settingsToDraft(DEFAULT_SETTINGS);
				self._draft.enabled = curEnabled;
				draft = self._draft;
				renderDraftValues();
				sync();
			}
		}, '恢复默认参数');

		var renderDraftValues = function() {
			Object.keys(fieldRefs).forEach(function(key) {
				var el = fieldRefs[key];
				if (el.type === 'checkbox')
					el.checked = !!draft[key];
				else
					el.value = String(draft[key] == null ? '' : draft[key]);
			});
		};

		var buildField = function(key) {
			var spec = SETTING_FIELDS[key];
			var errEl = E('span', { 'class': 'zaudit-field-error' }, '');
			errorEls[key] = errEl;
			var input = E('input', {
				type: 'number',
				min: String(spec.min),
				max: String(spec.max),
				step: '1',
				value: String(draft[key] == null ? '' : draft[key]),
				input: function(ev) {
					draft[key] = ev.target.value;
					sync();
				},
				change: function(ev) {
					draft[key] = ev.target.value;
					sync();
				}
			});
			fieldRefs[key] = input;
			return E('label', { 'class': 'zaudit-setting' }, [
				E('span', { 'class': 'zaudit-setting-label' }, spec.label),
				E('span', { 'class': 'zaudit-setting-control' }, input),
				E('span', { 'class': 'zaudit-setting-hint' }, spec.hint),
				errEl
			]);
		};

		var toggleField = function(key, label, desc) {
			var cb = E('input', {
				type: 'checkbox',
				checked: draft[key] ? 'checked' : null,
				change: function(ev) {
					draft[key] = ev.target.checked;
					sync();
				}
			});
			fieldRefs[key] = cb;
			return E('label', { 'class': 'zaudit-toggle' }, [
				cb,
				E('span', { 'class': 'zaudit-toggle-text' }, nonNull([
					E('span', { 'class': 'zaudit-toggle-label' }, label),
					desc ? E('span', { 'class': 'zaudit-toggle-desc' }, desc) : null
				]))
			]);
		};

		var intervalWrap = E('div', { 'class': 'zaudit-setting-wrap' }, [
			buildField('persist_interval_sec')
		]);

		var sync = function() {
			var errors = self.validateSettingsDraft();
			Object.keys(SETTING_FIELDS).forEach(function(key) {
				var el = errorEls[key];
				if (!el)
					return;
				if (errors[key]) {
					el.textContent = errors[key];
					el.classList.add('is-visible');
				} else {
					el.textContent = '';
					el.classList.remove('is-visible');
				}
			});
			var dirty = self.draftDirty();
			var hasErr = Object.keys(errors).length > 0;
			dirtyBadge.textContent = self._saving ? '正在保存并重载…' : (dirty ? '有未保存更改' : '已与配置同步');
			dirtyBadge.className = 'zaudit-dirty-badge' + (dirty ? ' is-dirty' : '');
			saveBtn.disabled = !!self._saving || !dirty || hasErr;
			saveBtn.textContent = self._saving ? '保存中…' : '保存并应用';
			resetBtn.disabled = !!self._saving || !dirty;
			defaultsBtn.disabled = !!self._saving;
			Object.keys(fieldRefs).forEach(function(key) {
				if (key !== 'enabled')
					fieldRefs[key].disabled = !!self._saving;
			});
			if (intervalWrap) {
				var on = !!draft.persist;
				intervalWrap.classList.toggle('is-dim', !on);
			}
		};

		renderDraftValues();
		sync();

		return E('div', { 'class': 'zaudit-stack' }, [
			E('div', { 'class': 'zaudit-card' }, [
				E('div', { 'class': 'zaudit-card-head' }, [
					E('span', {}, '引擎与 NPU 协同设置'),
					dirtyBadge
				]),
				E('div', { 'class': 'zaudit-setting-group' }, [
					E('div', { 'class': 'zaudit-setting-group-title' }, '采集开关'),
					toggleField('enabled', '启用 NPU 协同行为审计', '关闭态 0 内存 / 内核静态键 NOP；开启后由 NPU/Netfilter 首包提取并回传 ubus。'),
					toggleField('quic_decrypt', 'ARMv8-CE QUIC v1/v2 首包 SNI 解密并反哺 SQM', '受下方速率预算保护，达到预算后跳过解密。'),
					toggleField('log_dns', '记录 DNS 域名查询', '包含局域网、透明劫持与转发 DNS。'),
					toggleField('log_l4', '记录无域名纯 L4 连接', '用于游戏 / P2P 等无法提取域名的连接画像。')
				]),
				E('div', { 'class': 'zaudit-setting-group' }, [
					E('div', { 'class': 'zaudit-setting-group-title' }, '性能参数'),
					buildField('quic_budget_pps'),
					buildField('dedup_window_sec'),
					buildField('max_records')
				]),
				E('div', { 'class': 'zaudit-setting-group' }, [
					E('div', { 'class': 'zaudit-setting-group-title' }, '断电安全持久化'),
					toggleField('persist', '开启 UBIFS 持久化快照', '重启后恢复最近聚合记录与去重计数；快照硬上限 96 KiB。'),
					intervalWrap
				]),
				E('div', { 'class': 'zaudit-form-actions' }, [
					E('div', { 'class': 'zaudit-form-actions-left' }, [
						resetBtn,
						defaultsBtn
					]),
					saveBtn
				])
			]),
			E('div', { 'class': 'zaudit-hint' }, '“恢复默认参数”仅重置参数项，不改变当前启用状态；修改后需点击“保存并应用”才会写入 UCI 并重载守护进程。')
		]);
	},

	buildDom: function(data) {
		var self = this;
		if (!data)
			data = emptyData({ running: 0, enabled: 0 });
		this.lastData = data;
		var st = data.status || {};
		var running = !!st.running && !!st.enabled;
		var sid = resolveAuditSection(false);
		var uciEnabled = uci.get('zte_audit', sid, 'enabled') === '1';
		var alerts = this.computeAlerts(data);

		var updatedEl = E('span', { 'class': 'zaudit-updated', 'data-role': 'updated' },
			this.lastUpdated ? '更新于 ' + fmtTime(Math.floor(this.lastUpdated / 1000), false) : '尚未刷新');

		var banner = E('div', { 'class': 'zaudit-banner' + (running ? '' : ' is-off') }, [
			E('div', { 'class': 'zaudit-banner-main' }, [
				E('div', { 'class': 'zaudit-title-row' }, [
					E('span', { 'class': 'zaudit-dot' + (running ? '' : ' off'), 'aria-hidden': 'true' }),
					E('span', {}, running
						? 'NPU 协同零轮询行为审计运行中（首包提取 + ZCAM/SE-HASH 硬卸载）'
						: (uciEnabled ? '审计已启用但守护进程未响应' : 'NPU 行为审计待机中（内核 Static Key = NOP · 0 KiB 动态内存）'))
				]),
				E('div', { 'class': 'zaudit-sub' }, running
					? ('NPU 硬卸载流表: ZCAM ' + fmtNum(st.hw_zcam_flows) + ' 条 / SE-HASH ' + fmtNum(st.hw_ddr_flows) +
					   ' 条 · RFC 9001/9369 ARMv8-CE 双自检: ' + (st.selftest_ok ? '通过' : '未就绪') +
					   ' · 会话聚合合并: ' + fmtNum(st.dedup_merged) + ' 次' +
					   (st.uptime_sec ? ' · 已运行 ' + fmtUptime(st.uptime_sec) : ''))
					: '默认不注册任何 Netfilter 钩子，对吞吐量与现有功能零开销零干扰；点击右侧按钮可一键启用。')
			]),
			E('div', { 'class': 'zaudit-banner-actions' }, [
				updatedEl,
				E('label', { 'class': 'zaudit-auto-toggle' }, [
					E('input', {
						type: 'checkbox',
						checked: this.autoRefresh ? 'checked' : null,
						change: function(ev) { self.autoRefresh = ev.target.checked; }
					}),
					E('span', {}, '自动刷新')
				]),
				E('button', {
					'type': 'button',
					'class': 'cbi-button zaudit-btn-ghost',
					title: '立即刷新状态与记录',
					click: function() { self.refreshView(true); }
				}, this._loading ? '刷新中…' : '刷新'),
				E('button', {
					'type': 'button',
					'class': running ? 'cbi-button cbi-button-reset' : 'cbi-button cbi-button-apply',
					disabled: this._saving ? 'disabled' : null,
					click: function() {
						if (self._saving)
							return;
						if (self.activeTab === 'settings' && self._draft && self.draftDirty()) {
							ui.addTimeLimitedNotification(null,
								E('p', '引擎设置页有未保存的更改，请先保存或还原后再切换审计总开关。'), 3000, 'notice');
							return;
						}
						var s = self.readUciSettings();
						s.enabled = !(running || uciEnabled);
						self.saveSettings(s);
					}
				}, this._saving ? '处理中…' : (running ? '停用审计 (释放内存)' : '一键启用 NPU 审计'))
			])
		]);

		var alertEl = alerts.length ? E('div', { 'class': 'zaudit-alerts', 'aria-live': 'polite' }, alerts.map(function(a) {
			return E('div', { 'class': 'zaudit-alert is-' + a.level }, nonNull([
				E('span', { 'class': 'zaudit-alert-mark', 'aria-hidden': 'true' }),
				E('div', { 'class': 'zaudit-alert-body' }, [
					E('div', { 'class': 'zaudit-alert-title' }, a.title),
					E('div', { 'class': 'zaudit-alert-detail' }, a.detail)
				]),
				a.action ? E('button', {
					'type': 'button',
					'class': 'cbi-button zaudit-alert-action',
					click: a.action
				}, a.actionLabel || '处理') : null
			]));
		})) : null;

		var kpiDef = [
			{
				label: '捕获连接 / 聚合事件',
				val: fmtNum(st.total_events),
				foot: '内存保留 ' + fmtNum(st.stored_records) + ' / ' + fmtNum(st.max_records || 0) + ' 条',
				title: '查看全部行为流',
				action: function() {
					self.filterMac = '';
					self.filterProto = '';
					self.filterAction = '';
					self.filterQuery = '';
					self.filterWindow = 0;
					self.filterSort = 'time_desc';
					self.page = 1;
					self.activeTab = 'stream';
					self.refreshView(true);
				}
			},
			{
				label: 'QUIC v1/v2 (HTTP/3)',
				val: fmtNum(st.quic_hits),
				foot: '后量子 2 包拼接 ' + fmtNum(st.pq_2pkt_hits) + ' 次',
				title: '筛选 QUIC 行为',
				action: function() {
					self.activeTab = 'stream';
					self.applyFilter({ proto: 'QUIC' });
				}
			},
			{
				label: 'TLS / HTTP 网站流',
				val: fmtNum(Number(st.tls_hits || 0) + Number(st.http_hits || 0)),
				foot: 'ECH 加密扩展 ' + fmtNum(st.ech_hits) + ' 次',
				title: '筛选 TLS 行为',
				action: function() {
					self.activeTab = 'stream';
					self.applyFilter({ proto: 'TLS' });
				}
			},
			{
				label: 'DNS 查询',
				val: fmtNum(st.dns_hits),
				foot: '识别唯一域名 ' + fmtNum(st.unique_domains) + ' 个',
				title: '筛选 DNS 行为',
				action: function() {
					self.activeTab = 'stream';
					self.applyFilter({ proto: 'DNS' });
				}
			},
			{
				label: '活跃终端',
				val: fmtNum(st.active_clients),
				foot: '查看终端行为画像 →',
				title: '打开终端画像',
				action: function() { self.switchTab('clients'); }
			},
			{
				label: '规则告警 / SQM 阻断',
				val: fmtNum(st.rule_alerts) + ' / ' + fmtNum(st.sqm_block_hits),
				foot: '规则 ' + fmtNum(st.rules_enabled || 0) + '/' + fmtNum(st.rules_total || 0) + ' 启用 · 溢出丢弃 ' + fmtNum(st.dropped_ring),
				title: '打开规则与告警',
				action: function() { self.switchTab('rules'); }
			}
		];

		var kpis = E('div', { 'class': 'zaudit-kpis' }, kpiDef.map(function(k) {
			return E('button', {
				'type': 'button',
				'class': 'zaudit-kpi',
				title: k.title,
				click: k.action
			}, [
				E('div', { 'class': 'zaudit-kpi-label' }, k.label),
				E('div', { 'class': 'zaudit-kpi-val' }, k.val),
				E('div', { 'class': 'zaudit-kpi-foot' }, k.foot)
			]);
		}));

		var tabsDef = [
			[ 'overview', '态势总览', null ],
			[ 'stream', '实时行为流', null ],
			[ 'clients', '终端行为画像', data.status && data.status.running ? Number(st.active_clients || 0) : null ],
			[ 'domains', '热门域名排行', null ],
			[ 'rules', '规则与告警', Number(st.rule_alerts || 0) > 0 ? fmtNum(st.rule_alerts) : (Number(st.rules_invalid || 0) > 0 ? '!' : null) ],
			[ 'settings', '引擎与 NPU 协同设置', null ]
		];
		var tabButtons = tabsDef.map(function(t) {
			var active = self.activeTab === t[0];
			return E('button', {
				'type': 'button',
				role: 'tab',
				id: 'zaudit-tab-' + t[0],
				'aria-selected': active ? 'true' : 'false',
				'aria-controls': 'zaudit-panel-' + t[0],
				tabindex: active ? '0' : '-1',
				'class': 'zaudit-tab' + (active ? ' active' : '') + (t[0] === 'rules' && t[2] === '!' ? ' has-warn' : ''),
				click: function() { self.switchTab(t[0]); },
				keydown: function(ev) {
					var keys = [ 'overview', 'stream', 'clients', 'domains', 'rules', 'settings' ];
					var pos = keys.indexOf(self.activeTab);
					var next = -1;
					if (ev.key === 'ArrowRight') next = (pos + 1) % keys.length;
					else if (ev.key === 'ArrowLeft') next = (pos + keys.length - 1) % keys.length;
					else if (ev.key === 'Home') next = 0;
					else if (ev.key === 'End') next = keys.length - 1;
					if (next >= 0) {
						ev.preventDefault();
						self.switchTab(keys[next]);
						var nb = self.rootEl && self.rootEl.querySelector('#zaudit-tab-' + keys[next]);
						if (nb) nb.focus();
					}
				}
			}, nonNull([
				t[1],
				t[2] != null ? E('span', { 'class': 'zaudit-tab-badge' + (t[2] === '!' ? ' is-warn' : '') }, String(t[2])) : null
			]));
		});
		var tabs = E('div', { 'class': 'zaudit-tabs', role: 'tablist', 'aria-label': '审计视图切换' }, tabButtons);

		var body;
		if (this.activeTab === 'overview')
			body = this.renderOverviewTab(data);
		else if (this.activeTab === 'clients')
			body = this.renderClientsTab(data);
		else if (this.activeTab === 'domains')
			body = this.renderDomainsTab(data);
		else if (this.activeTab === 'rules')
			body = this.renderRulesTab(data);
		else if (this.activeTab === 'settings')
			body = this.renderSettingsTab();
		else
			body = this.renderStreamTab(data);

		var panel = E('div', {
			'class': 'zaudit-panel',
			role: 'tabpanel',
			id: 'zaudit-panel-' + this.activeTab,
			'aria-labelledby': 'zaudit-tab-' + this.activeTab
		}, [ body ]);

		return E('div', { 'class': 'zaudit-root' + (this._loading ? ' is-loading' : '') }, nonNull([
			banner,
			alertEl,
			kpis,
			tabs,
			panel
		]));
	},

	refreshDomOnly: function() {
		if (!this.rootEl)
			return;
		var data = this.lastData || emptyData({ running: 0, enabled: 0 });
		dom.content(this.rootEl, Array.from(this.buildDom(data).childNodes));
	},

	dataSignature: function(data) {
		return JSON.stringify({
			state: [ this.activeTab, this.page, this.pageSize, this.filterMac, this.filterProto,
				 this.filterAction, this.filterQuery, this.filterWindow, this.filterSort,
				 this.overviewWindow, this._lastError, this._saving, this._loading ],
			data: data
		});
	},

	refreshView: function(force) {
		var self = this;
		if (this._inFlight && !force)
			return Promise.resolve();
		var gen = ++this._reqGen;
		this._inFlight = true;
		this._loading = true;
		if (this.rootEl)
			this.rootEl.classList.add('is-loading');
		return this.fetchLive().then(function(data) {
			if (gen !== self._reqGen)
				return;
			self._inFlight = false;
			self._loading = false;
			self._lastError = null;
			self.lastUpdated = Date.now();
			var sig = self.dataSignature(data);
			if (sig === self._sig && self.rootEl) {
				self.lastData = data;
				var upd = self.rootEl.querySelector('[data-role="updated"]');
				if (upd)
					upd.textContent = '更新于 ' + fmtTime(Math.floor(self.lastUpdated / 1000), false);
				self.rootEl.classList.remove('is-loading');
				return;
			}
			self._sig = sig;
			self.lastData = data;
			if (self.rootEl) {
				var tabId = document.activeElement && document.activeElement.id;
				var keepTabFocus = typeof tabId === 'string' && tabId.indexOf('zaudit-tab-') === 0;
				dom.content(self.rootEl, Array.from(self.buildDom(data).childNodes));
				if (keepTabFocus) {
					var tb = self.rootEl.querySelector('#zaudit-tab-' + self.activeTab);
					if (tb)
						tb.focus();
				}
			}
		}).catch(function(err) {
			if (gen !== self._reqGen)
				return;
			self._inFlight = false;
			self._loading = false;
			self._lastError = (err && err.message) ? err.message : String(err);
			self.lastUpdated = Date.now();
			self._sig = '';
			if (self.rootEl) {
				self.rootEl.classList.remove('is-loading');
				self.refreshDomOnly();
			}
		});
	},

	render: function(data) {
		var self = this;
		this.lastData = data;
		this.rootEl = this.buildDom(data);

		poll.add(function() {
			if (!self.autoRefresh || self._saving)
				return Promise.resolve();
			if (self.activeTab === 'settings')
				return Promise.resolve();
			var ae = document.activeElement;
			if (ae && (ae.tagName === 'INPUT' || ae.tagName === 'SELECT' || ae.tagName === 'TEXTAREA'))
				return Promise.resolve();
			return self.refreshView(false);
		}, 5);

		return E('div', { 'class': 'cbi-map' }, [
			E('h2', {}, '网络行为审计'),
			this.rootEl
		]);
	},

	handleSaveApply: null,
	handleSave: null,
	handleReset: null
});

function fmtUptime(sec) {
	var s = Number(sec || 0);
	if (s < 60)
		return s + ' 秒';
	if (s < 3600)
		return Math.floor(s / 60) + ' 分 ' + (s % 60) + ' 秒';
	var h = Math.floor(s / 3600);
	var m = Math.floor((s % 3600) / 60);
	if (h < 24)
		return h + ' 小时 ' + m + ' 分';
	return Math.floor(h / 24) + ' 天 ' + (h % 24) + ' 小时';
}
