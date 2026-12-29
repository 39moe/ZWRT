'use strict';
'require baseclass';

/*
 * Shared presentation helpers for the zte-sqm view modules.
 * Kept in one module so the main view, wizard, audit and drill panels
 * cannot drift apart on formatting or queue metadata.
 */

var QUEUE_META = [
	{ q: 0, name: _('Q0 · Control & Real-time'), short: _('Control/Calls'), color: '#ef4444' },
	{ q: 1, name: _('Q1 · Gaming & Meetings'), short: _('Gaming/Meetings'), color: '#f97316' },
	{ q: 2, name: _('Q2 · Social & Messaging'),   short: _('Social & messaging'), color: '#eab308' },
	{ q: 3, name: _('Q3 · Live Video & Priority Web'), short: _('Live/Web'), color: '#10b981' },
	{ q: 4, name: _('Q4 · Video & Audio / General'), short: _('Video & audio'), color: '#06b6d4' },
	{ q: 5, name: _('Q5 · Long Video Buffering'),   short: _('Video buffer'), color: '#3b82f6' },
	{ q: 6, name: _('Q6 · Cloud & Fast Downloads'), short: _('Fast downloads'), color: '#6366f1' },
	{ q: 7, name: _('Q7 · Background BT/P2P'), short: _('P2P background'), color: '#94a3b8' }
];

var WEIGHT_PRESETS = [
	{ id: 'smart',   label: _('Smart Balanced'), weights: [245760, 65536, 65536, 16384, 16384, 16384, 4096, 1536] },
	{ id: 'esports', label: _('Gaming Ultra-Low Latency'), weights: [262143, 131072, 65536, 16384, 16384, 8192, 3072, 1536] },
	{ id: 'stream',  label: _('Live & Media First'), weights: [196608, 65536, 49152, 32768, 32768, 24576, 4096, 1536] },
	{ id: 'equal',   label: _('Even 8 Queues'),   weights: [16384,  16384, 16384, 16384, 16384, 16384, 16384, 16384] }
];

function matchWeightPreset(weightsArr, strictMaskOrBool) {
	if (!Array.isArray(weightsArr) || weightsArr.length < 8)
		return null;
	var sMask = (typeof strictMaskOrBool === 'number') ? (strictMaskOrBool & 0xff) : (strictMaskOrBool ? 1 : 0);
	for (var i = 0; i < WEIGHT_PRESETS.length; i++) {
		var pr = WEIGHT_PRESETS[i];
		var ok = true;
		for (var q = 0; q < 8; q++) {
			if ((sMask & (1 << q)) !== 0)
				continue;
			if (Number(weightsArr[q]) !== Number(pr.weights[q])) {
				ok = false;
				break;
			}
		}
		if (ok)
			return pr.id;
	}
	return null;
}

function fmtBytes(b) {
	var n = Number(b) || 0;
	if (n >= 1073741824) return (n / 1073741824).toFixed(2) + ' GB';
	if (n >= 1048576)    return (n / 1048576).toFixed(1) + ' MB';
	if (n >= 1024)       return (n / 1024).toFixed(1) + ' KB';
	return n + ' B';
}

function fmtKbps(kbps) {
	var k = Number(kbps) || 0;
	if (k <= 0) return _('Unlimited');
	if (k >= 1000000) return (k / 1000000).toFixed(2) + ' Gbps';
	if (k >= 1000)    return (k / 1000).toFixed(k % 1000 === 0 ? 0 : 1) + ' Mbps';
	return Math.round(k) + ' kbps';
}

function fmtLiveRateKbps(kbps) {
	var k = Number(kbps) || 0;
	if (k <= 0) return '0 kbps';
	if (k >= 1000000) return (k / 1000000).toFixed(2) + ' Gbps';
	if (k >= 1000)    return (k / 1000).toFixed(1) + ' Mbps';
	return Math.round(k) + ' kbps';
}

function fmtCompactNum(n) {
	var v = Number(n) || 0;
	if (v >= 1000000) return (v / 1000000).toFixed(1) + 'M';
	if (v >= 1000)    return (v / 1000).toFixed(1) + 'K';
	return String(v);
}

function localTodayYmd() {
	var d = new Date();
	var pad = function(x) { return (x < 10 ? '0' : '') + x; };
	return d.getFullYear() + '-' + pad(d.getMonth() + 1) + '-' + pad(d.getDate());
}

function describeOafDb(cfg) {
	var present = !!cfg.oaf_db_present;
	var valid = present && (cfg.oaf_db_valid !== false);
	var enabled = cfg.oaf_db_enabled !== false;
	var ver = Number(cfg.oaf_db_ver) || 0;
	var size = Number(cfg.oaf_db_size) || 0;
	var apps = Number(cfg.oaf_db_apps) || 0;
	var domains = Number(cfg.oaf_db_domains) || 0;
	var sigs = Number(cfg.oaf_db_sigs) || 0;
	var rules = domains + sigs;
	var hasIcons = !!(valid && cfg.oaf_db_icons === true);
	var iconBytes = Number(cfg.oaf_db_icon_bytes) || 0;
	var iconNote = hasIcons ? (' ' + _('· includes icon pack') + (iconBytes ? (' (' + fmtBytes(iconBytes) + ')') : '')) : '';
	var verLabel = ver ? ('ZOAF v' + ver) : 'ZOAF';
	var info = {
		present: present,
		valid: valid,
		enabled: enabled,
		ver: ver,
		size: size,
		apps: apps,
		domains: domains,
		sigs: sigs,
		rules: rules,
		hasIcons: hasIcons,
		iconBytes: iconBytes
	};

	if (!present) {
		info.pillCls = 'zsqm-pill-off';
		info.boxCls = '';
		info.tagCls = 'zsqm-tag-neutral';
		info.tagText = _('Not installed');
		info.shortText = _('oaf.db · not installed');
		info.kpiText = _('oaf.db not installed');
		info.detailText = _('No external rule database at /etc/sqm-npu/oaf.db; click "Upload oaf.db" to import a ZOAF v2/v3 package (v3 can include an icon pack), or write custom_oaf.cfg below.');
	} else if (!valid) {
		info.pillCls = 'zsqm-pill-warn';
		info.boxCls = 'is-err';
		info.tagCls = 'zsqm-tag-err';
		info.tagText = _('Validation failed');
		info.shortText = _('oaf.db · invalid format');
		info.kpiText = _('oaf.db validation failed (') + fmtBytes(size) + ')';
		info.detailText = _('File exists (') + fmtBytes(size) + _('), but ZOAF header or CRC32 validation failed; upload a valid oaf.db or remove it.');
	} else if (!enabled) {
		info.pillCls = 'zsqm-pill-warn';
		info.boxCls = 'is-warn';
		info.tagCls = 'zsqm-tag-warn';
		info.tagText = verLabel + ' ' + _('· disabled');
		info.shortText = _('oaf.db · disabled (') + fmtBytes(size) + ')';
		info.kpiText = _('oaf.db disabled ·') + ' ' + fmtBytes(size);
		info.detailText = verLabel + ' · ' + fmtBytes(size) + ' · ' + apps + ' ' + _('applications /') + ' ' + domains + ' ' + _('domains /') + ' ' + sigs + ' ' + _('signatures') + iconNote + _('(loading disabled in Advanced).');
	} else {
		info.pillCls = 'zsqm-pill-ok';
		info.boxCls = 'is-ok';
		info.tagCls = 'zsqm-tag-ok';
		info.tagText = verLabel + ' ' + _('· ready');
		info.shortText = 'oaf.db · ' + (apps ? (apps + ' ' + _('applications')) : (rules + ' ' + _('rules'))) + ' (' + fmtBytes(size) + ')';
		info.kpiText = 'oaf.db ' + verLabel + ' · ' + fmtBytes(size) + ' (' + apps + ' ' + _('applications/') + rules + ' ' + _('rules)');
		info.detailText = verLabel + ' ' + _('· size') + ' ' + fmtBytes(size) + ' ' + _('· contains') + ' ' + apps + ' ' + _('apps ·') + ' ' + domains + ' ' + _('domain rules ·') + ' ' + sigs + ' ' + _('L7 signatures') + iconNote + _('(kept on upgrade).');
	}
	return info;
}

function fmtClock(ts) {
	var d = new Date(Number(ts) || 0);
	if (isNaN(d.getTime())) return '—';
	function p2(n) { return (n < 10 ? '0' : '') + n; }
	return p2(d.getHours()) + ':' + p2(d.getMinutes()) + ':' + p2(d.getSeconds());
}

function fmtDateTimeShort(ts) {
	var d = new Date(Number(ts) || 0);
	if (isNaN(d.getTime())) return '—';
	function p2(n) { return (n < 10 ? '0' : '') + n; }
	return p2(d.getMonth() + 1) + '-' + p2(d.getDate()) + ' ' + p2(d.getHours()) + ':' + p2(d.getMinutes()) + ':' + p2(d.getSeconds());
}


/* Unified monochrome line icons (16x16, 1.5 px stroke, currentColor). */
var ICON_SHAPES = {
	alert: [
		{ tag: 'path', d: 'M8 2.1 14.2 13.4H1.8L8 2.1Z' },
		{ tag: 'path', d: 'M8 6.2v3.2' },
		{ tag: 'circle', cx: 8, cy: 11.2, r: 0.8, fillCurrent: true }
	],
	check: [
		{ tag: 'path', d: 'M2.6 8.2 6.2 11.8 13.4 4.4' }
	],
	close: [
		{ tag: 'path', d: 'M3.4 3.4 12.6 12.6' },
		{ tag: 'path', d: 'M12.6 3.4 3.4 12.6' }
	],
	info: [
		{ tag: 'circle', cx: 8, cy: 8, r: 6 },
		{ tag: 'path', d: 'M8 7.2v4' },
		{ tag: 'circle', cx: 8, cy: 4.9, r: 0.8, fillCurrent: true }
	],
	search: [
		{ tag: 'circle', cx: 7, cy: 7, r: 4.2 },
		{ tag: 'path', d: 'M10.2 10.2 13.8 13.8' }
	],
	monitor: [
		{ tag: 'rect', x: 1.8, y: 2.6, width: 12.4, height: 8.6, rx: 1.5 },
		{ tag: 'path', d: 'M5.2 13.5h5.6M8 11.2v2.3' }
	],
	chevronDown: [
		{ tag: 'path', d: 'M3.5 6 8 10.5 12.5 6' }
	]
};

function iconSvg(name, size, extraClass) {
	var s = Number(size) > 0 ? Number(size) : 16;
	var shapes = ICON_SHAPES[name] || [];
	var el = document.createElementNS('http://www.w3.org/2000/svg', 'svg');
	el.setAttribute('viewBox', '0 0 16 16');
	el.setAttribute('width', String(s));
	el.setAttribute('height', String(s));
	el.setAttribute('fill', 'none');
	el.setAttribute('stroke', 'currentColor');
	el.setAttribute('stroke-width', '1.5');
	el.setAttribute('stroke-linecap', 'round');
	el.setAttribute('stroke-linejoin', 'round');
	el.setAttribute('aria-hidden', 'true');
	el.setAttribute('class', 'zsqm-icon' + (extraClass ? (' ' + extraClass) : ''));
	shapes.forEach(function(sh) {
		var node = document.createElementNS('http://www.w3.org/2000/svg', sh.tag);
		Object.keys(sh).forEach(function(k) {
			if (k === 'tag' || k === 'fillCurrent') return;
			node.setAttribute(k, String(sh[k]));
		});
		if (sh.fillCurrent) {
			node.setAttribute('fill', 'currentColor');
			node.setAttribute('stroke', 'none');
		}
		el.appendChild(node);
	});
	return el;
}

return baseclass.extend({
	fmtClock: fmtClock,
	fmtDateTimeShort: fmtDateTimeShort,
	QUEUE_META: QUEUE_META,
	WEIGHT_PRESETS: WEIGHT_PRESETS,
	matchWeightPreset: matchWeightPreset,
	fmtBytes: fmtBytes,
	fmtKbps: fmtKbps,
	fmtLiveRateKbps: fmtLiveRateKbps,
	fmtCompactNum: fmtCompactNum,
	localTodayYmd: localTodayYmd,
	describeOafDb: describeOafDb,
	iconSvg: iconSvg
});
