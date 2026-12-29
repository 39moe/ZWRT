'use strict';
'require baseclass';
'require dom';
'require ui';
'require zte-sqm.common as sqmCommon';

/*
 * Modern control-center components for the zte-sqm "Schedule / L7 Control"
 * panel. Kept in a separate module so the main view stays readable.
 *
 * Security notes:
 *  - Every string that can originate from the device (hostname, MAC, app or
 *    host names, unknown audit event ids, search queries) is rendered through
 *    document.createTextNode()/textContent or setAttribute(); never innerHTML.
 *  - SVG charts use createElementNS + textContent only.
 *  - CSV export quotes fields and neutralises spreadsheet formula prefixes.
 *  - All inline style values are numeric and clamped locally.
 */

var fmtBytes = sqmCommon.fmtBytes;
var fmtKbps = sqmCommon.fmtKbps;
var iconSvg = sqmCommon.iconSvg;

var EVENT_CHART_ORDER = [ 'app_block', 'app_limit', 'quota_hit', 'doh_guard', 'pcdn_alert' ];

var EVENT_DEFS = {
	app_block:  { label: _('L7 application blocking'),     short: _('Block'), badge: 'zsqm-tag-err',    chart: 'evt-block' },
	app_limit:  { label: _('L7 app HW limit'),     short: _('Limit'), badge: 'zsqm-tag-info',   chart: 'evt-limit' },
	quota_hit:  { label: _('Daily quota exceeded'),     short: _('Quota'), badge: 'zsqm-tag-warn',   chart: 'evt-quota' },
	doh_guard:  { label: _('Evasion blocked (DoH/proxy)'), short: _('Evasion'), badge: 'zsqm-tag-purple', chart: 'evt-evasion' },
	pcdn_alert: { label: _('High-upload PCDN alert'),   short: _('PCDN'), badge: 'zsqm-tag-warn',   chart: 'evt-pcdn' }
};

function eventMeta(ev) {
	var k = String(ev || '');
	if (Object.prototype.hasOwnProperty.call(EVENT_DEFS, k))
		return EVENT_DEFS[k];
	return { label: _('Other policy event'), short: _('Other'), badge: 'zsqm-tag-neutral', chart: 'evt-other' };
}

function txt(v) {
	return document.createTextNode(v === null || v === undefined ? '' : String(v));
}

function safeText(v, max) {
	var s = String(v === null || v === undefined ? '' : v);
	s = s.replace(/[\u0000-\u001f\u007f]/g, ' ').trim();
	var lim = Number(max) > 0 ? Number(max) : 80;
	return s.length > lim ? (s.slice(0, lim - 1) + '…') : s;
}

function clampNum(v, min, max) {
	var n = Number(v);
	if (!isFinite(n)) n = min;
	if (n < min) n = min;
	if (n > max) n = max;
	return n;
}

function svgEl(tag, attrs, children) {
	var el = document.createElementNS('http://www.w3.org/2000/svg', tag);
	if (attrs) {
		Object.keys(attrs).forEach(function(k) {
			if (attrs[k] !== null && attrs[k] !== undefined)
				el.setAttribute(k, String(attrs[k]));
		});
	}
	if (Array.isArray(children)) {
		children.forEach(function(c) {
			if (c) el.appendChild(c);
		});
	} else if (typeof children === 'string') {
		el.textContent = children;
	}
	return el;
}

function fmtDuration(sec) {
	var s = Math.max(0, Math.floor(Number(sec) || 0));
	if (s <= 0) return _('< 1s');
	if (s < 60) return s + _('s');
	var m = Math.floor(s / 60), rs = s % 60;
	if (m < 60) return m + _('min') + (rs > 0 ? (rs + _('s')) : '');
	var h = Math.floor(m / 60), rm = m % 60;
	return h + _('h') + (rm > 0 ? (rm + _('min')) : '');
}

function fmtAge(sec) {
	return fmtDuration(Math.max(0, Number(sec) || 0)) + _('ago');
}

function fmtDateStamp(d) {
	var dt = d instanceof Date ? d : new Date();
	var pad = function(x) { return (x < 10 ? '0' : '') + x; };
	return dt.getFullYear() + pad(dt.getMonth() + 1) + pad(dt.getDate()) + '-' +
		pad(dt.getHours()) + pad(dt.getMinutes()) + pad(dt.getSeconds());
}

function normalizeAudit(a) {
	if (!a || typeof a !== 'object')
		return null;
	var age = Number(a.age_sec);
	if (!isFinite(age) || age < 0) age = 0;
	return {
		raw: a,
		event: safeText(a.event, 32) || 'unknown',
		age: age,
		mac: safeText(a.mac, 32),
		hostname: safeText(a.hostname, 64),
		cat_id: Number(a.cat_id) || 0,
		app_id: Number(a.app_id) || 0,
		cat_name: safeText(a.cat_name, 64),
		app_name: safeText(a.app_name, 64),
		action_val: Number(a.action_val) || 0,
		value: Number(a.value) || 0
	};
}

function normalizeAudits(audits) {
	var out = [];
	if (!Array.isArray(audits))
		return out;
	for (var i = 0; i < audits.length; i++) {
		var n = normalizeAudit(audits[i]);
		if (n) out.push(n);
	}
	return out;
}

function auditLabel(e, labelFn) {
	if (typeof labelFn === 'function') {
		try {
			var s = labelFn(e.cat_name, e.app_name);
			if (s) return safeText(s, 96);
		} catch (err) {}
	}
	var parts = [];
	if (e.cat_name) parts.push(e.cat_name);
	if (e.app_name && e.app_name !== e.cat_name) parts.push(e.app_name);
	return parts.join(' · ') || _('Other');
}

function auditShortLabel(e, labelFn) {
	if (typeof labelFn === 'function') {
		try {
			var s = labelFn(e.cat_name, e.app_name);
			if (s) return safeText(s, 96);
		} catch (err) {}
	}
	if (e.app_name) return e.app_name;
	if (e.cat_name) return e.cat_name;
	return _('Other');
}

function auditDetailText(a) {
	if (!a || typeof a !== 'object')
		return '';
	var ev = String(a.event || '');
	var val = Number(a.value) || 0;
	var act = Number(a.action_val) || 0;
	if (ev === 'app_limit')
		return _('PLCR limit attached ↓') + fmtKbps(val);
	if (ev === 'pcdn_alert')
		return _('cumulative upload') + ' ' + val + ' ' + _('MB (>3x download)');
	if (ev === 'quota_hit') {
		if (act === 7 || act === 2)
			return _('Quota exceeded → rate limit') + (val > 0 ? (' ↓' + fmtKbps(val)) : '');
		return _('Quota exceeded → block');
	}
	if (ev === 'doh_guard')
		return _('Blocked encrypted DNS / proxy tunnel');
	if (ev === 'app_block')
		return _('TCP RST block + hardware flow removed');
	return '';
}

function filterAuditEvents(events, state, labelFn) {
	var q = safeText(state && state.l7LogQuery, 80).toLowerCase();
	var type = String((state && state.l7LogEvent) || 'all');
	var range = String((state && state.l7LogRange) || 'all');
	var maxAge = Infinity;
	if (range === '1h') maxAge = 3600;
	else if (range === '24h') maxAge = 86400;
	else if (range === '7d') maxAge = 604800;
	var out = [];
	events.forEach(function(e) {
		if (type !== 'all' && e.event !== type)
			return;
		if (e.age > maxAge)
			return;
		if (q) {
			var hay = [
				e.hostname, e.mac, e.cat_name, e.app_name, e.event,
				eventMeta(e.event).label, auditDetailText(e), auditShortLabel(e, labelFn)
			].join(' ').toLowerCase();
			if (hay.indexOf(q) < 0)
				return;
		}
		out.push(e);
	});
	return out;
}

function countEventTypes(events) {
	var counts = {};
	EVENT_CHART_ORDER.forEach(function(k) { counts[k] = 0; });
	counts.other = 0;
	events.forEach(function(e) {
		var k = Object.prototype.hasOwnProperty.call(EVENT_DEFS, e.event) ? e.event : 'other';
		counts[k] = (counts[k] || 0) + 1;
	});
	return counts;
}

function buildAuditGroups(events) {
	var map = {};
	var order = [];
	events.forEach(function(e) {
		var key = [ e.event, e.mac, e.cat_id, e.app_id, e.action_val ].join('|');
		var g = map[key];
		if (!g) {
			g = map[key] = {
				key: key,
				event: e.event,
				mac: e.mac,
				hostname: e.hostname,
				cat_name: e.cat_name,
				app_name: e.app_name,
				action_val: e.action_val,
				count: 0,
				newest: e.age,
				oldest: e.age,
				maxValue: 0,
				events: []
			};
			order.push(key);
		}
		g.count++;
		g.events.push(e);
		if (e.age < g.newest) g.newest = e.age;
		if (e.age > g.oldest) g.oldest = e.age;
		if (e.value > g.maxValue) g.maxValue = e.value;
		if (!g.hostname && e.hostname) g.hostname = e.hostname;
	});
	order.sort(function(a, b) {
		return (map[a].newest - map[b].newest) || (map[b].count - map[a].count);
	});
	return order.map(function(k) {
		var g = map[k];
		g.events.sort(function(a, b) { return a.age - b.age; });
		return g;
	});
}

function buildHourlyBins(events) {
	var bins = [];
	for (var h = 0; h < 24; h++)
		bins.push({ ageHour: h, total: 0, by: {} });
	events.forEach(function(e) {
		var h = Math.floor(e.age / 3600);
		if (h < 0 || h > 23) return;
		var k = Object.prototype.hasOwnProperty.call(EVENT_DEFS, e.event) ? e.event : 'other';
		bins[h].total++;
		bins[h].by[k] = (bins[h].by[k] || 0) + 1;
	});
	/* Oldest (23 h ago) first, newest (current hour) last. */
	return bins.slice().reverse();
}

function buildHourlySvg(bins) {
	var W = 320, H = 122, padL = 22, padR = 6, padT = 8, padB = 22;
	var plotW = W - padL - padR, plotH = H - padT - padB;
	var max = 1;
	bins.forEach(function(b) { if (b.total > max) max = b.total; });
	var step = plotW / 24;
	var barW = Math.max(4, step - 4);
	var kids = [];

	/* Background grid */
	[ 0, 0.5, 1 ].forEach(function(frac) {
		var y = padT + plotH * (1 - frac);
		kids.push(svgEl('line', {
			x1: padL, y1: y.toFixed(1), x2: W - padR, y2: y.toFixed(1),
			'class': 'zsqm-hour-grid'
		}));
	});
	kids.push(svgEl('text', { x: padL - 5, y: padT + 4, 'text-anchor': 'end', 'class': 'zsqm-chart-axis' }, String(max)));
	kids.push(svgEl('text', { x: padL - 5, y: padT + plotH + 3, 'text-anchor': 'end', 'class': 'zsqm-chart-axis' }, '0'));

	bins.forEach(function(b, idx) {
		var x = padL + idx * step + (step - barW) / 2;
		var g = svgEl('g', { 'class': 'zsqm-hour-col' });
		var tip = b.ageHour === 0
			? _('Last hour')
			: _('%s h ago').format(String(b.ageHour));
		var detail = b.total ? (tip + ' · ' + b.total + ' ' + _('events')) : (tip + ' · ' + _('No events'));
		g.appendChild(svgEl('title', {}, detail));
		g.appendChild(svgEl('rect', {
			x: x.toFixed(1), y: padT, width: barW.toFixed(1), height: plotH,
			rx: 2, 'class': 'zsqm-hour-track'
		}));
		var yBottom = padT + plotH;
		EVENT_CHART_ORDER.concat([ 'other' ]).forEach(function(k) {
			var n = b.by[k] || 0;
			if (!n) return;
			var h = Math.max(1.5, (n / max) * plotH);
			var y = Math.max(padT, yBottom - h);
			var rect = svgEl('rect', {
				x: x.toFixed(1), y: y.toFixed(1), width: barW.toFixed(1),
				height: Math.min(h, yBottom - padT).toFixed(1),
				rx: 1.5, 'class': 'zsqm-hour-seg ' + (k === 'other' ? 'evt-other' : EVENT_DEFS[k].chart)
			});
			g.appendChild(rect);
			yBottom = y;
		});
		kids.push(g);
	});

	kids.push(svgEl('text', { x: padL, y: H - 5, 'text-anchor': 'start', 'class': 'zsqm-chart-axis' }, _('24 h ago')));
	kids.push(svgEl('text', { x: W - padR, y: H - 5, 'text-anchor': 'end', 'class': 'zsqm-chart-axis' }, _('Now')));

	return svgEl('svg', {
		'viewBox': '0 0 ' + W + ' ' + H,
		'class': 'zsqm-hour-svg',
		'role': 'img',
		'aria-label': _('Events in the last 24 hours')
	}, kids);
}

function buildMiniHourlySvg(bins) {
	var W = 118, H = 34, pad = 2;
	var step = (W - pad * 2) / 24;
	var barW = Math.max(2, step - 1.4);
	var max = 1;
	bins.forEach(function(b) { if (b.total > max) max = b.total; });
	var kids = [];
	bins.forEach(function(b, idx) {
		var x = pad + idx * step;
		kids.push(svgEl('rect', {
			x: x.toFixed(1), y: pad, width: barW.toFixed(1), height: (H - pad * 2).toFixed(1),
			rx: 1, 'class': 'zsqm-mini-track'
		}));
		if (!b.total) return;
		var totalH = Math.max(2, (b.total / max) * (H - pad * 2));
		var yBottom = H - pad;
		EVENT_CHART_ORDER.concat([ 'other' ]).forEach(function(k) {
			var n = b.by[k] || 0;
			if (!n) return;
			var h = Math.max(1, (n / max) * (H - pad * 2));
			var y = Math.max(pad, yBottom - h);
			kids.push(svgEl('rect', {
				x: x.toFixed(1), y: y.toFixed(1), width: barW.toFixed(1),
				height: Math.min(h, totalH).toFixed(1), rx: 1,
				'class': 'zsqm-hour-seg ' + (k === 'other' ? 'evt-other' : EVENT_DEFS[k].chart)
			}));
			yBottom = y;
		});
	});
	return svgEl('svg', {
		'viewBox': '0 0 ' + W + ' ' + H,
		'class': 'zsqm-mini-bars',
		'aria-hidden': 'true'
	}, kids);
}

function buildDonutSvg(counts, total) {
	var r = 44, c = 2 * Math.PI * r;
	var kids = [
		svgEl('circle', {
			cx: 70, cy: 70, r: r, fill: 'none',
			'stroke-width': 16, 'class': 'zsqm-donut-track'
		})
	];
	var offset = 0;
	if (total > 0) {
		EVENT_CHART_ORDER.concat([ 'other' ]).forEach(function(k) {
			var n = Number(counts[k]) || 0;
			if (!n) return;
			var len = (n / total) * c;
			var meta = EVENT_DEFS[k] || { label: _('Other policy event'), chart: 'evt-other' };
			var seg = svgEl('circle', {
				cx: 70, cy: 70, r: r, fill: 'none',
				'stroke-width': 16,
				'class': 'zsqm-donut-seg ' + meta.chart,
				'stroke-dasharray': len.toFixed(2) + ' ' + Math.max(0, c - len).toFixed(2),
				'stroke-dashoffset': (-offset).toFixed(2),
				'transform': 'rotate(-90 70 70)'
			});
			seg.appendChild(svgEl('title', {},
				meta.label + ' × ' + n + ' (' + Math.round((n / total) * 100) + '%)'));
			kids.push(seg);
			offset += len;
		});
	}
	kids.push(svgEl('text', { x: 70, y: 67, 'text-anchor': 'middle', 'class': 'zsqm-donut-total' }, String(total)));
	kids.push(svgEl('text', { x: 70, y: 85, 'text-anchor': 'middle', 'class': 'zsqm-donut-sub' }, _('Events')));
	return svgEl('svg', {
		'viewBox': '0 0 140 140',
		'class': 'zsqm-donut-svg',
		'role': 'img',
		'aria-label': _('Event type breakdown')
	}, kids);
}

function buildMiniRing(pct, tone) {
	var r = 17, c = 2 * Math.PI * r;
	var val = clampNum(pct, 0, 100);
	var off = c * (1 - val / 100);
	var cls = tone === 'warn' ? ' is-warn' : (tone === 'ok' ? ' is-ok' : '');
	return svgEl('svg', {
		'viewBox': '0 0 44 44',
		'class': 'zsqm-mini-ring' + cls,
		'aria-hidden': 'true'
	}, [
		svgEl('circle', { cx: 22, cy: 22, r: r, 'class': 'zsqm-ring-track' }),
		svgEl('circle', {
			cx: 22, cy: 22, r: r,
			'class': 'zsqm-ring-value',
			'stroke-dasharray': c.toFixed(2) + ' ' + c.toFixed(2),
			'stroke-dashoffset': off.toFixed(2),
			'transform': 'rotate(-90 22 22)',
			'style': '--zsqm-ring-c:' + c.toFixed(2) + ';--zsqm-ring-off:' + off.toFixed(2) + ';'
		}),
		svgEl('text', { x: 22, y: 25.5, 'text-anchor': 'middle', 'class': 'zsqm-ring-text' }, Math.round(val) + '%')
	]);
}

function buildL7Gauge(pct, used, max) {
	var r = 56, c = 2 * Math.PI * r;
	var val = clampNum(pct, 0, 100);
	var off = c * (1 - val / 100);
	var tone = val >= 80 ? ' is-warn' : '';
	return svgEl('svg', {
		'viewBox': '0 0 150 150',
		'class': 'zsqm-gauge-svg' + tone,
		'role': 'img',
		'aria-label': _('L7 hardware bucket utilization')
	}, [
		svgEl('circle', { cx: 75, cy: 75, r: r, 'class': 'zsqm-gauge-track' }),
		svgEl('circle', {
			cx: 75, cy: 75, r: r,
			'class': 'zsqm-gauge-value',
			'stroke-dasharray': c.toFixed(2) + ' ' + c.toFixed(2),
			'stroke-dashoffset': off.toFixed(2),
			'transform': 'rotate(-90 75 75)',
			'style': '--zsqm-gauge-c:' + c.toFixed(2) + ';--zsqm-gauge-off:' + off.toFixed(2) + ';'
		}),
		svgEl('text', { x: 75, y: 72, 'text-anchor': 'middle', 'class': 'zsqm-gauge-num' }, Math.round(val) + '%'),
		svgEl('text', { x: 75, y: 93, 'text-anchor': 'middle', 'class': 'zsqm-gauge-sub' },
			String(used) + ' / ' + String(max) + ' · ' + _('PLCR buckets'))
	]);
}

function policyIllustrationSvg() {
	return svgEl('svg', {
		'viewBox': '0 0 132 96',
		'class': 'zsqm-policy-illustration',
		'aria-hidden': 'true'
	}, [
		svgEl('rect', { x: 8, y: 66, width: 116, height: 20, rx: 10, 'class': 'zsqm-ill-ground' }),
		svgEl('rect', { x: 28, y: 34, width: 76, height: 38, rx: 10, 'class': 'zsqm-ill-box' }),
		svgEl('circle', { cx: 40, cy: 53, r: 3.2, 'class': 'zsqm-ill-dot' }),
		svgEl('circle', { cx: 51, cy: 53, r: 3.2, 'class': 'zsqm-ill-dot is-soft' }),
		svgEl('rect', { x: 60, y: 49, width: 32, height: 8, rx: 4, 'class': 'zsqm-ill-line' }),
		svgEl('path', { d: 'M44 72v10M64 72v10M84 72v10', 'class': 'zsqm-ill-stroke' }),
		svgEl('path', {
			d: 'M100 14l18 7v12c0 12-7.5 20-18 25-10.5-5-18-13-18-25V21l18-7z',
			'class': 'zsqm-ill-shield'
		}),
		svgEl('path', { d: 'M92.5 33.5l5.2 5.2 10.2-11', 'class': 'zsqm-ill-check' })
	]);
}

function emptyBucketSvg() {
	return svgEl('svg', {
		'viewBox': '0 0 116 78',
		'class': 'zsqm-bucket-illustration',
		'aria-hidden': 'true'
	}, [
		svgEl('rect', { x: 10, y: 56, width: 96, height: 14, rx: 7, 'class': 'zsqm-ill-ground' }),
		svgEl('rect', { x: 30, y: 22, width: 56, height: 34, rx: 8, 'class': 'zsqm-ill-box' }),
		svgEl('path', { d: 'M42 32h32M42 40h22', 'class': 'zsqm-ill-stroke' }),
		svgEl('path', { d: 'M38 56v10M58 56v10M78 56v10', 'class': 'zsqm-ill-stroke' }),
		svgEl('circle', { cx: 96, cy: 18, r: 8, 'class': 'zsqm-ill-orb' }),
		svgEl('path', { d: 'M18 30l6-6M16 16l8 2M104 38l6 5', 'class': 'zsqm-ill-spark' })
	]);
}

function renderQuotaProgress(qMin, qMb, usedSec, usedMb, quotaHit) {
	var rows = [];
	if (qMin > 0) {
		var up = clampNum((usedSec * 100) / (qMin * 60), 0, 100);
		rows.push({
			kind: 'duration',
			label: _('Time quota'),
			value: fmtDuration(usedSec) + ' / ' + qMin + _('min'),
			pct: up
		});
	}
	if (qMb > 0) {
		var tp = clampNum((usedMb * 100) / qMb, 0, 100);
		rows.push({
			kind: 'traffic',
			label: _('Traffic quota'),
			value: (Number(usedMb) || 0) + ' MB / ' + qMb + ' MB',
			pct: tp
		});
	}
	if (!rows.length)
		return '';
	return E('div', { 'class': 'zsqm-quota-bars' + (quotaHit ? ' is-hit' : '') }, [
		E('div', { 'class': 'zsqm-quota-head' }, [
			E('span', {}, _('Today\'s quota progress')),
			quotaHit ? E('span', { 'class': 'zsqm-text-err' }, _('Quota exceeded, control active')) : ''
		])
	].concat(rows.map(function(row) {
		return E('div', { 'class': 'zsqm-quota-row is-' + row.kind }, [
			E('div', { 'class': 'zsqm-quota-meta' }, [
				E('span', { 'class': 'zsqm-quota-k' }, [ txt(row.label) ]),
				E('span', { 'class': 'zsqm-quota-v' }, [ txt(row.value) ]),
				E('strong', { 'class': 'zsqm-quota-pct' }, [ txt(Math.round(row.pct) + '%') ])
			]),
			E('div', { 'class': 'zsqm-qbar' }, [
				E('div', {
					'class': 'zsqm-qbar-fill',
					'style': 'width:' + row.pct.toFixed(1) + '%;'
				})
			])
		]);
	})));
}


var methods = {
	renderQuotaProgress: function(qMin, qMb, usedSec, usedMb, quotaHit) {
		return renderQuotaProgress(qMin, qMb, usedSec, usedMb, quotaHit);
	},

	renderPolicyEmptyState: function() {
		var self = this;
		var steps = [
			{
				n: '1',
				title: _('Select a client'),
				desc: _('Pick an unmanaged client above in one click, or specify its MAC / hostname.')
			},
			{
				n: '2',
				title: _('Choose the scope'),
				desc: _('Pick one of the 12 categories or a specific app, with optional QUIC fallback and anti-evasion.')
			},
			{
				n: '3',
				title: _('Set schedule and quotas'),
				desc: _('Choose the time window, daily time/traffic quota, and block, rate-limit or VIP action.')
			}
		];
		return E('div', { 'class': 'zsqm-policy-empty', 'data-role': 'policy-empty' }, [
			E('div', { 'class': 'zsqm-policy-empty-art' }, [ policyIllustrationSvg() ]),
			E('div', { 'class': 'zsqm-policy-empty-main' }, [
				E('div', { 'class': 'zsqm-policy-empty-title' }, _('No client control policies yet')),
				E('div', { 'class': 'zsqm-policy-empty-desc' },
					_('Create your first policy in three steps to enforce schedule control, quotas and anti-evasion on a client\'s apps or categories.')),
				E('div', { 'class': 'zsqm-policy-steps' }, steps.map(function(st) {
					return E('div', { 'class': 'zsqm-policy-step' }, [
						E('span', { 'class': 'zsqm-policy-step-n' }, st.n),
						E('div', {}, [
							E('div', { 'class': 'zsqm-policy-step-t' }, st.title),
							E('div', { 'class': 'zsqm-policy-step-d' }, st.desc)
						])
					]);
				})),
				E('div', { 'class': 'zsqm-btn-row' }, [
					E('button', {
						'type': 'button',
						'class': 'cbi-button cbi-button-add',
						'click': function() { self.openMacPolicyModal('', ''); }
					}, _('+ New control policy')),
					E('button', {
						'type': 'button',
						'class': 'cbi-button',
						'click': function() {
							self.activePanel = 'behavior';
							self.refreshActiveView();
							return self.fetchPanelData(false);
						}
					}, _('Open client behavior'))
				])
			])
		]);
	},

	renderUnmanagedQuickCards: function(unmanagedClients, appLabelFn) {
		var self = this;
		if (!Array.isArray(unmanagedClients) || !unmanagedClients.length)
			return '';
		var shown = unmanagedClients.slice(0, 6);
		var more = unmanagedClients.length - shown.length;
		return E('div', { 'class': 'zsqm-unmanaged-box' }, [
			E('div', { 'class': 'zsqm-unmanaged-head' }, [
				E('div', {}, [
					E('span', { 'class': 'zsqm-unmanaged-title' }, _('Online unmanaged clients')),
					E('span', { 'class': 'zsqm-unmanaged-count' }, [ txt(unmanagedClients.length) ]),
					E('span', { 'class': 'zsqm-muted' }, ' ' + _('· click a card to create a policy for that device'))
				])
			]),
			E('div', { 'class': 'zsqm-unmanaged-grid' }, shown.map(function(cl) {
				var mac = safeText(cl.mac, 32);
				var name = safeText(cl.hostname || cl.ip || cl.mac, 64);
				var ip = safeText(cl.ip || '', 48);
				var traffic = fmtBytes((Number(cl.rx_bytes) || 0) + (Number(cl.tx_bytes) || 0));
				var topRaw = (cl.apps && cl.apps[0] && cl.apps[0].app_name) ? cl.apps[0].app_name : '';
				var topApp = '';
				if (topRaw) {
					try { topApp = appLabelFn ? safeText(appLabelFn(topRaw), 48) : safeText(topRaw, 48); }
					catch (err) { topApp = safeText(topRaw, 48); }
				}
				return E('button', {
					'type': 'button',
					'class': 'zsqm-unmanaged-card',
					'data-mac': mac.toLowerCase(),
					'title': _('Create a policy for %s').format(name),
					'click': function() {
						self.openMacPolicyModal(cl.mac, cl.hostname || cl.ip);
					}
				}, [
					E('div', { 'class': 'zsqm-unmanaged-avatar' }, [
						svgEl('svg', { 'viewBox': '0 0 24 24', 'class': 'zsqm-udev-svg', 'aria-hidden': 'true' }, [
							svgEl('rect', { x: 3, y: 4, width: 18, height: 12, rx: 2.5, fill: 'none', stroke: 'currentColor', 'stroke-width': 1.6 }),
							svgEl('path', { d: 'M8 20h8M12 16v4', fill: 'none', stroke: 'currentColor', 'stroke-width': 1.6, 'stroke-linecap': 'round' })
						])
					]),
					E('div', { 'class': 'zsqm-unmanaged-info' }, [
						E('div', { 'class': 'zsqm-unmanaged-name' }, [ txt(name) ]),
						E('div', { 'class': 'zsqm-unmanaged-meta' }, [
							txt((ip ? ip + ' · ' : '') + mac)
						]),
						E('div', { 'class': 'zsqm-unmanaged-tags' }, [
							E('span', { 'class': 'zsqm-unmanaged-tag' }, [ txt(_('Today %s').format(traffic)) ]),
							topApp ? E('span', { 'class': 'zsqm-unmanaged-tag is-app' }, [ txt(_('Active: %s').format(topApp)) ]) : ''
						].filter(Boolean))
					]),
					E('span', { 'class': 'zsqm-unmanaged-cta' }, _('+ Control'))
				]);
			}).concat(more > 0 ? [
				E('div', { 'class': 'zsqm-unmanaged-more' }, [
					txt(_('%s more unmanaged clients; specify their MAC in "+ New control policy".').format(String(more)))
				])
			] : []))
		]);
	},

	renderControlOverview: function(opts) {
		var o = opts || {};
		var clients = Array.isArray(o.clients) ? o.clients.filter(function(c) { return c && typeof c === 'object'; }) : [];
		var sections = Array.isArray(o.sections) ? o.sections.filter(function(sec) { return sec && typeof sec === 'object'; }) : [];
		var appLimits = Array.isArray(o.appLimits) ? o.appLimits.filter(function(al) { return al && typeof al === 'object'; }) : [];
		var audits = normalizeAudits(o.audits);
		var unmanaged = Array.isArray(o.unmanagedClients) ? o.unmanagedClients.filter(function(c) { return c && typeof c === 'object'; }) : [];
		var st = o.st || {};
		var cfg = st.config || {};
		var findLiveRule = typeof o.findLiveRule === 'function' ? o.findLiveRule : function() { return null; };

		var enabledCount = 0, activeCount = 0;
		sections.forEach(function(sec) {
			if (sec && sec.enabled !== '0') {
				enabledCount++;
				var lr = findLiveRule(sec);
				if (lr && lr.active) activeCount++;
			}
		});
		var policyTotal = sections.length;
		var activePct = policyTotal > 0 ? (activeCount * 100 / policyTotal) : 0;

		var onlineCount = clients.filter(function(c) { return c && c.mac; }).length;
		var managedCount = Math.max(0, onlineCount - unmanaged.length);
		var managedPct = onlineCount > 0 ? (managedCount * 100 / onlineCount) : 0;

		var capUsed = Math.max(0, Number(cfg.cap_buckets) || 0);
		var capMax = Math.max(1, Number(cfg.cap_buckets_max) || 2028);
		var capPct = clampNum(capUsed * 100 / capMax, 0, 100);

		var recent = audits.filter(function(e) { return e.age <= 86400; });
		var counts = countEventTypes(recent);
		var bins = buildHourlyBins(recent);

		function card(key, label, value, unit, footNodes, visual) {
			return E('div', { 'class': 'zsqm-ov-card', 'data-ov-card': key }, [
				E('div', { 'class': 'zsqm-ov-main' }, [
					E('div', { 'class': 'zsqm-ov-label' }, [ txt(label) ]),
					E('div', { 'class': 'zsqm-ov-value' }, [
						E('span', {}, [ txt(value) ]),
						unit ? E('span', { 'class': 'zsqm-ov-unit' }, [ txt(unit) ]) : ''
					].filter(Boolean)),
					E('div', { 'class': 'zsqm-ov-foot' }, footNodes)
				]),
				E('div', { 'class': 'zsqm-ov-visual' }, [ visual || '' ])
			]);
		}

		var evtFoot = [];
		EVENT_CHART_ORDER.forEach(function(k) {
			if (!counts[k]) return;
			evtFoot.push(E('span', { 'class': 'zsqm-ov-evt-dot ' + EVENT_DEFS[k].chart }, [
				E('span', { 'class': 'zsqm-evt-dot ' + EVENT_DEFS[k].chart }),
				txt(EVENT_DEFS[k].short + ' ' + counts[k])
			]));
		});
		if (!evtFoot.length)
			evtFoot.push(E('span', { 'class': 'zsqm-muted' }, _('No events in the last 24 hours')));

		return E('div', { 'class': 'zsqm-ov-grid', 'data-role': 'control-overview' }, [
			card('policies', _('Active policies'), String(activeCount), _('rules'),
				[ txt(_('%s enabled · %s total').format(String(enabledCount), String(policyTotal))) ],
				buildMiniRing(activePct, 'accent')),
			card('clients', _('Online unmanaged clients'), String(unmanaged.length), _('devices'),
				[ txt(_('%s online · %s managed').format(String(onlineCount), String(managedCount))) ],
				buildMiniRing(managedPct, managedPct >= 100 ? 'ok' : 'warn')),
			card('buckets', _('L7 hardware buckets'), String(capUsed), '/ ' + String(capMax),
				[ txt(_('%s%% used · %s app limits').format(String(Math.round(capPct)), String(appLimits.length))) ],
				buildMiniRing(capPct, capPct >= 80 ? 'warn' : 'accent')),
			card('events', _('L7 events (24 h)'), String(recent.length), _('events'),
				evtFoot,
				buildMiniHourlySvg(bins))
		]);
	},

	renderL7LimitDashboard: function(appLimits, clientByMac, labelFn) {
		var self = this;
		var list = Array.isArray(appLimits) ? appLimits.filter(function(al) { return al && typeof al === 'object'; }) : [];
		var st = self.lastStatus || {};
		var cfg = st.config || {};
		var capUsed = Math.max(0, Number(cfg.cap_buckets) || 0);
		var capMax = Math.max(1, Number(cfg.cap_buckets_max) || 2028);
		var capPct = clampNum(capUsed * 100 / capMax, 0, 100);

		var byMac = clientByMac && typeof clientByMac === 'object' ? clientByMac : {};
		var sorted = list.slice().sort(function(a, b) {
			return ((Number(b.flows) || 0) - (Number(a.flows) || 0)) ||
				((Number(b.down_kbps) || 0) - (Number(a.down_kbps) || 0)) ||
				String(a.label || a.app_name || '').localeCompare(String(b.label || b.app_name || ''));
		});
		var maxRate = 1;
		sorted.forEach(function(al) {
			var up = Number(al.up_kbps) || 0;
			var dn = Number(al.down_kbps) || 0;
			if (up > maxRate) maxRate = up;
			if (dn > maxRate) maxRate = dn;
		});

		var rows = sorted.map(function(al) {
			var label = '';
			if (typeof labelFn === 'function') {
				try { label = safeText(labelFn(al.cat_name || '', al.app_name || al.label || '', al) || '', 96); }
				catch (err) { label = ''; }
			}
			if (!label) label = safeText(al.label || al.app_name || ('#' + (al.app_id || al.cat_id || '')), 96);
			var mac = safeText(al.mac || '', 32);
			var cl = mac ? byMac[mac.toLowerCase()] : null;
			var scope = mac
				? ((cl && cl.hostname ? (safeText(cl.hostname, 64) + ' · ') : '') + mac)
				: _('Shared by all LAN clients');
			var upK = Number(al.up_kbps) || 0;
			var dnK = Number(al.down_kbps) || 0;
			var upPct = upK > 0 ? clampNum(upK * 100 / maxRate, 0, 100) : 0;
			var dnPct = dnK > 0 ? clampNum(dnK * 100 / maxRate, 0, 100) : 0;
			var flows = Number(al.flows) || 0;
			var active = flows > 0;
			var tgtArg = Number(al.app_id) > 0 ? ('app:' + al.app_id) : ('cat:' + al.cat_id);
			return E('div', { 'class': 'zsqm-l7-row' + (active ? ' is-active' : ''), 'data-l7-row': '1' }, [
				E('div', { 'class': 'zsqm-l7-row-main' }, [
					E('div', { 'class': 'zsqm-l7-row-top' }, [
						E('span', { 'class': 'zsqm-l7-dot' + (active ? ' is-on' : '') }),
						E('strong', { 'class': 'zsqm-l7-name', 'title': label }, [ txt(label) ]),
						E('span', { 'class': 'zsqm-l7-flows' + (active ? ' is-on' : '') },
							[ txt(flows + ' ' + _('flows')) ])
					]),
					E('div', { 'class': 'zsqm-l7-scope' }, [ txt(scope) ])
				]),
				E('div', { 'class': 'zsqm-l7-bars' }, [
					E('div', { 'class': 'zsqm-l7-bar-line' }, [
						E('span', { 'class': 'zsqm-l7-bar-k is-up' }, _('↑')),
						E('div', { 'class': 'zsqm-l7-bar-track' }, [
							E('div', {
								'class': 'zsqm-l7-bar-fill is-up',
								'style': 'width:' + upPct.toFixed(1) + '%;'
							})
						]),
						E('span', { 'class': 'zsqm-l7-bar-v' }, [ txt(upK > 0 ? fmtKbps(upK) : _('Unlimited')) ])
					]),
					E('div', { 'class': 'zsqm-l7-bar-line' }, [
						E('span', { 'class': 'zsqm-l7-bar-k is-down' }, _('↓')),
						E('div', { 'class': 'zsqm-l7-bar-track' }, [
							E('div', {
								'class': 'zsqm-l7-bar-fill is-down',
								'style': 'width:' + dnPct.toFixed(1) + '%;'
							})
						]),
						E('span', { 'class': 'zsqm-l7-bar-v' }, [ txt(dnK > 0 ? fmtKbps(dnK) : _('Unlimited')) ])
					])
				]),
				E('div', { 'class': 'zsqm-l7-row-actions' }, [
					E('button', {
						'type': 'button',
						'class': 'cbi-button zsqm-btn-sm',
						'click': function() {
							self.openAppLimitModal({
								app_id: al.app_id,
								cat_id: al.cat_id,
								name: al.app_name,
								mac: al.mac || 'any',
								up_kbps: al.up_kbps,
								down_kbps: al.down_kbps
							});
						}
					}, _('Edit')),
					E('button', {
						'type': 'button',
						'class': 'cbi-button cbi-button-remove zsqm-btn-sm',
						'click': function() {
							return self.runCtlAndRefresh(['app-limit', 'del', tgtArg, al.mac || 'any'],
								_('App hardware limit removed.'));
						}
					}, _('Remove'))
				])
			]);
		});

		var emptyState = E('div', { 'class': 'zsqm-l7-empty' }, [
			E('div', { 'class': 'zsqm-l7-empty-art' }, [ emptyBucketSvg() ]),
			E('div', { 'class': 'zsqm-l7-empty-main' }, [
				E('div', { 'class': 'zsqm-l7-empty-title' }, _('No L7 application rate limits configured')),
				E('div', { 'class': 'zsqm-muted' },
					_('Open Client Behavior and click any category or app to create a PLCR hardware bucket for that app or category.')),
				E('div', { 'class': 'zsqm-btn-row' }, [
					E('button', {
						'type': 'button',
						'class': 'cbi-button cbi-button-action',
						'click': function() {
							self.activePanel = 'behavior';
							self.refreshActiveView();
							return self.fetchPanelData(false);
						}
					}, _('Pick apps in Client Behavior')),
					E('button', {
						'type': 'button',
						'class': 'cbi-button',
						'click': function() { self.openAppLimitModal({}); }
					}, _('+ Add app rate limit'))
				])
			])
		]);

		return E('div', { 'class': 'zsqm-card zsqm-l7-card' }, [
			E('div', { 'class': 'zsqm-sec-hd' }, [
				E('div', {}, [
					E('div', { 'class': 'zsqm-sec-title' }, _('L7 app / category rate-limit buckets')),
					E('div', { 'class': 'zsqm-muted' },
						_('Runs 24/7 regardless of schedules, rate-limiting matched apps or categories with NPU dual hardware buckets; restored after reboot.'))
				]),
				E('div', { 'class': 'zsqm-btn-row' }, [
					E('button', {
						'type': 'button',
						'class': 'cbi-button cbi-button-action zsqm-btn-sm',
						'click': function() { self.openAppLimitModal({}); }
					}, _('+ Add App Hardware Limit')),
					list.length ? E('button', {
						'type': 'button',
						'class': 'cbi-button cbi-button-remove zsqm-btn-sm',
						'click': function() {
							return self.runCtlAndRefresh(['app-limit', 'clear'], _('Cleared all L7 app and category hardware limits.'));
						}
					}, _('Clear All App Limits')) : ''
				].filter(Boolean))
			]),
			E('div', { 'class': 'zsqm-l7-layout' }, [
				E('div', { 'class': 'zsqm-l7-gauge-box' + (capPct >= 80 ? ' is-warn' : '') }, [
					buildL7Gauge(capPct, capUsed, capMax),
					E('div', { 'class': 'zsqm-l7-gauge-meta' }, [
						E('div', { 'class': 'zsqm-l7-gauge-title' }, _('Hardware bucket capacity')),
						E('div', { 'class': 'zsqm-l7-gauge-desc' },
							_('%s app limits').format(String(list.length)))
					])
				]),
				E('div', { 'class': 'zsqm-l7-ranks' }, rows.length ? rows : emptyState)
			])
		]);
	},

	renderL7AuditCard: function(audits, labelFn) {
		var self = this;
		if (typeof labelFn === 'function')
			self._l7LabelFn = labelFn;
		var events = normalizeAudits(audits);
		var allowedEvents = [ 'all' ].concat(EVENT_CHART_ORDER);
		var allowedRanges = [ 'all', '1h', '24h', '7d' ];
		if (allowedEvents.indexOf(self.l7LogEvent) < 0) self.l7LogEvent = 'all';
		if (allowedRanges.indexOf(self.l7LogRange) < 0) self.l7LogRange = 'all';
		if (!self.l7LogOpen || typeof self.l7LogOpen !== 'object')
			self.l7LogOpen = {};

		var chartsHost = E('div', { 'class': 'zsqm-log-charts' });
		var summaryHost = E('div', { 'class': 'zsqm-log-summary', 'aria-live': 'polite' });
		var resultsHost = E('div', { 'class': 'zsqm-log-results' });
		var exportJsonBtn = E('button', {
			'type': 'button',
			'class': 'cbi-button zsqm-btn-sm',
			'data-role': 'export-l7-json',
			'click': function() { self.exportL7Audit('json'); }
		}, _('Export JSON'));
		var exportCsvBtn = E('button', {
			'type': 'button',
			'class': 'cbi-button zsqm-btn-sm',
			'data-role': 'export-l7-csv',
			'click': function() { self.exportL7Audit('csv'); }
		}, _('Export CSV'));

		var eventChipButtons = [];
		var rangeChipButtons = [];
		var searchInput;

		function currentFiltered() {
			var st = {
				l7LogQuery: self.l7LogQuery,
				l7LogEvent: self.l7LogEvent,
				l7LogRange: self.l7LogRange
			};
			return filterAuditEvents(events, st, labelFn);
		}

		function renderCharts(filtered) {
			var counts = countEventTypes(filtered);
			var total = filtered.length;
			var bins = buildHourlyBins(filtered);
			var legendItems = EVENT_CHART_ORDER.concat([ 'other' ]).map(function(k) {
				var n = Number(counts[k]) || 0;
				if (!n) return null;
				var meta = EVENT_DEFS[k] || { label: _('Other policy event'), chart: 'evt-other' };
				return E('div', { 'class': 'zsqm-legend-item' }, [
					E('span', { 'class': 'zsqm-evt-dot ' + meta.chart }),
					E('span', { 'class': 'zsqm-legend-label' }, [ txt(meta.label) ]),
					E('span', { 'class': 'zsqm-legend-val' }, [ txt(String(n) + ' · ' + Math.round((n / total) * 100) + '%') ])
				]);
			}).filter(Boolean);
			return E('div', { 'class': 'zsqm-log-charts-grid' }, [
				E('div', { 'class': 'zsqm-chart-card' }, [
					E('div', { 'class': 'zsqm-chart-head' }, [
						E('strong', {}, _('Event type breakdown')),
						E('span', { 'class': 'zsqm-muted' }, _('Based on current filters'))
					]),
					E('div', { 'class': 'zsqm-donut-wrap' }, [
						buildDonutSvg(counts, total),
						E('div', { 'class': 'zsqm-donut-legend' }, legendItems.length ? legendItems :
							[ E('span', { 'class': 'zsqm-muted' }, _('No events')) ])
					])
				]),
				E('div', { 'class': 'zsqm-chart-card' }, [
					E('div', { 'class': 'zsqm-chart-head' }, [
						E('strong', {}, _('Events in the last 24 hours')),
						E('span', { 'class': 'zsqm-muted' }, _('Stacked by hour · events older than 24 h are listed below only'))
					]),
					E('div', { 'class': 'zsqm-hour-wrap' }, [ buildHourlySvg(bins) ])
				])
			]);
		}

		function renderGroup(g, idx) {
			var meta = eventMeta(g.event);
			var label = auditLabel({
				cat_name: g.cat_name,
				app_name: g.app_name
			}, labelFn);
			var detail = '';
			if (g.event === 'pcdn_alert')
				detail = _('Cumulative upload reading %s MB').format(String(g.maxValue));
			else if (g.event === 'app_limit')
				detail = _('PLCR limit attached ↓') + fmtKbps(g.maxValue);
			else
				detail = auditDetailText({ event: g.event, value: g.maxValue, action_val: g.action_val });
			var latest = g.events[0];
			var headline = E('summary', { 'class': 'zsqm-log-group-summary' }, [
				E('span', { 'class': 'zsqm-log-sev ' + meta.chart }),
				E('span', { 'class': 'zsqm-log-event-tag ' + meta.badge }, [ txt(meta.label) ]),
				g.count > 1 ? E('span', { 'class': 'zsqm-log-count' }, [ txt('×' + g.count) ]) : '',
				E('span', { 'class': 'zsqm-log-dev' }, [
					E('strong', {}, [ txt(g.hostname || _('Unknown client')) ]),
					E('span', { 'class': 'zsqm-log-mac' }, [ txt(g.mac ? ' (' + g.mac + ')' : '') ])
				]),
				E('span', { 'class': 'zsqm-log-app' }, [ txt(label) ]),
				E('span', { 'class': 'zsqm-log-detail' }, [ txt(detail) ]),
				E('span', { 'class': 'zsqm-log-time' }, [ txt(fmtAge(latest.age)) ]),
				g.count > 1 ? E('span', { 'class': 'zsqm-log-chevron' }, [ iconSvg('chevronDown', 12) ]) : ''
			].filter(Boolean));

			if (g.count <= 1) {
				return E('div', { 'class': 'zsqm-log-group is-single', 'data-log-event': g.event }, [ headline ]);
			}
			var open = !!self.l7LogOpen[g.key];
			var detailRows = g.events.map(function(e) {
				return E('div', { 'class': 'zsqm-log-event-row' }, [
					E('span', { 'class': 'zsqm-log-event-time' }, [ txt(fmtAge(e.age)) ]),
					E('span', { 'class': 'zsqm-log-event-detail' }, [
						txt(auditDetailText(e) || meta.label)
					])
				]);
			});
			var det = E('details', {
				'class': 'zsqm-log-group is-grouped',
				'data-log-event': g.event,
				'data-group-count': String(g.count),
				'open': open ? 'open' : null
			}, [
				headline,
				E('div', { 'class': 'zsqm-log-event-list' }, detailRows)
			]);
			det.addEventListener('toggle', function() {
				if (det.open) self.l7LogOpen[g.key] = true;
				else delete self.l7LogOpen[g.key];
			});
			return det;
		}

		function renderResults() {
			var filtered = currentFiltered();
			var groups = buildAuditGroups(filtered);
			eventChipButtons.forEach(function(b) {
				var on = b.getAttribute('data-log-event') === (self.l7LogEvent || 'all');
				b.classList.toggle('is-active', on);
				b.setAttribute('aria-pressed', on ? 'true' : 'false');
			});
			rangeChipButtons.forEach(function(b) {
				var on = b.getAttribute('data-log-range') === (self.l7LogRange || 'all');
				b.classList.toggle('is-active', on);
				b.setAttribute('aria-pressed', on ? 'true' : 'false');
			});
			var total = events.length;
			var summary = filtered.length === total
				? _('%s events · %s groups').format(String(total), String(groups.length))
				: _('%s of %s events · %s groups').format(String(filtered.length), String(total), String(groups.length));
			dom.content(summaryHost, [ txt(summary) ]);
			if (!filtered.length) {
				dom.content(chartsHost, []);
				dom.content(resultsHost, [
					E('div', { 'class': 'zsqm-log-empty', 'data-role': 'log-empty' }, [
						E('div', { 'class': 'zsqm-log-empty-title' }, total ? _('No audit events match the current filters') : _('No L7 audit events yet')),
						E('div', { 'class': 'zsqm-muted' },
							total ? _('Adjust the search keyword, event type or time range, or clear the filters.') :
								_('App blocks, rate limits, quota hits, evasion blocks and high-upload PCDN alerts appear here as soon as the kernel records them.')),
						total ? E('button', {
							'type': 'button',
							'class': 'cbi-button cbi-button-action zsqm-btn-sm',
							'click': function() {
								self.l7LogQuery = '';
								self.l7LogEvent = 'all';
								self.l7LogRange = 'all';
								if (searchInput) searchInput.value = '';
								renderResults();
							}
						}, _('Clear filters')) : ''
					])
				]);
				exportJsonBtn.disabled = true;
				exportCsvBtn.disabled = true;
				return;
			}
			dom.content(chartsHost, [ renderCharts(filtered) ]);
			dom.content(resultsHost, [ E('div', { 'class': 'zsqm-log-groups' }, groups.map(renderGroup)) ]);
			exportJsonBtn.disabled = false;
			exportCsvBtn.disabled = false;
		}

		searchInput = E('input', {
			'type': 'search',
			'class': 'zsqm-log-search',
			'data-role': 'l7-log-search',
			'placeholder': _('Search client, MAC, app or event'),
			'aria-label': _('Search audit events'),
			'maxlength': '80',
			'value': self.l7LogQuery || '',
			'autocomplete': 'off'
		});
		var composing = false;
		var inputTimer = null;
		searchInput.addEventListener('compositionstart', function() { composing = true; });
		searchInput.addEventListener('compositionend', function() {
			composing = false;
			self.l7LogQuery = safeText(searchInput.value, 80);
			renderResults();
		});
		searchInput.addEventListener('input', function() {
			if (composing) return;
			self.l7LogQuery = safeText(searchInput.value, 80);
			if (inputTimer) clearTimeout(inputTimer);
			inputTimer = setTimeout(function() {
				inputTimer = null;
				if (resultsHost.isConnected) renderResults();
			}, 110);
		});

		var eventChips = [ { key: 'all', label: _('All events') } ].concat(
			EVENT_CHART_ORDER.map(function(k) {
				return { key: k, label: EVENT_DEFS[k].short };
			})
		);
		var rangeChips = [
			{ key: 'all', label: _('All time') },
			{ key: '1h', label: _('Last hour') },
			{ key: '24h', label: _('Last 24 hours') },
			{ key: '7d', label: _('Last 7 days') }
		];

		var autoToggle = E('input', {
			'type': 'checkbox',
			'class': 'zsqm-log-auto-check',
			'checked': self.pollPaused ? null : 'checked'
		});
		autoToggle.addEventListener('change', function() {
			self.pollPaused = !autoToggle.checked;
			if (autoToggle.blur) autoToggle.blur();
			self.refreshActiveView(true);
		});

		var toolbar = E('div', { 'class': 'zsqm-log-toolbar' }, [
			E('div', { 'class': 'zsqm-log-search-row' }, [
				E('div', { 'class': 'zsqm-log-search-box' }, [
					svgEl('svg', {
						'viewBox': '0 0 16 16', 'class': 'zsqm-log-search-ico', 'aria-hidden': 'true'
					}, [
						svgEl('circle', { cx: 7, cy: 7, r: 4.6, fill: 'none', stroke: 'currentColor', 'stroke-width': 1.5 }),
						svgEl('path', { d: 'M10.5 10.5L14 14', fill: 'none', stroke: 'currentColor', 'stroke-width': 1.5, 'stroke-linecap': 'round' })
					]),
					searchInput
				]),
				E('label', { 'class': 'zsqm-log-auto', 'title': _('Automatically reads device state about every 3 seconds when enabled') }, [
					autoToggle,
					E('span', {}, _('Auto refresh'))
				])
			]),
			E('div', { 'class': 'zsqm-log-filter-row' }, [
				E('div', { 'class': 'zsqm-log-filter-group', 'role': 'group', 'aria-label': _('Event') },
					eventChips.map(function(ch) {
						var btn = E('button', {
							'type': 'button',
							'class': 'zsqm-log-chip' + ((self.l7LogEvent || 'all') === ch.key ? ' is-active' : ''),
							'data-log-event': ch.key,
							'aria-pressed': (self.l7LogEvent || 'all') === ch.key ? 'true' : 'false',
							'click': function() {
								self.l7LogEvent = ch.key;
								renderResults();
							}
						}, ch.label);
						eventChipButtons.push(btn);
						return btn;
					})),
				E('div', { 'class': 'zsqm-log-filter-group', 'role': 'group', 'aria-label': _('Time range') },
					rangeChips.map(function(ch) {
						var btn = E('button', {
							'type': 'button',
							'class': 'zsqm-log-chip' + ((self.l7LogRange || 'all') === ch.key ? ' is-active' : ''),
							'data-log-range': ch.key,
							'aria-pressed': (self.l7LogRange || 'all') === ch.key ? 'true' : 'false',
							'click': function() {
								self.l7LogRange = ch.key;
								renderResults();
							}
						}, ch.label);
						rangeChipButtons.push(btn);
						return btn;
					}))
			])
		]);

		/* Initial paint */
		renderResults();

		return E('div', { 'class': 'zsqm-card zsqm-l7-log-card' }, [
			E('div', { 'class': 'zsqm-sec-hd' }, [
				E('div', {}, [
					E('div', { 'class': 'zsqm-sec-title' }, _('L7 app audit & anti-evasion log')),
					E('div', { 'class': 'zsqm-muted' }, _('Kernel ring buffer of the latest 64 L7 app blocks, limit attachments, quota hits, DoH/proxy evasions and abnormal PCDN uploads.'))
				]),
				E('div', { 'class': 'zsqm-btn-row' }, [
					exportJsonBtn,
					exportCsvBtn,
					E('button', {
						'type': 'button',
						'class': 'cbi-button zsqm-btn-sm',
						'click': function() { return self.fetchPanelData(false); }
					}, _('Refresh events'))
				])
			]),
			toolbar,
			summaryHost,
			chartsHost,
			resultsHost
		]);
	},

	exportL7Audit: function(format) {
		var self = this;
		var raw = (self.lastMacSnap && Array.isArray(self.lastMacSnap.audit)) ? self.lastMacSnap.audit : [];
		var events = normalizeAudits(raw);
		var filtered = filterAuditEvents(events, self, self._l7LabelFn);
		if (!filtered.length) {
			ui.addNotification(null, E('p', {}, _('No audit events to export under the current filters.')), 'warning');
			return;
		}
		var now = Date.now();
		var fmt = format === 'csv' ? 'csv' : 'json';
		var rows = filtered.map(function(e) {
			return {
				observed_at_approx: new Date(now - e.age * 1000).toISOString(),
				age_sec: Math.round(e.age),
				event: e.event,
				event_label: eventMeta(e.event).label,
				hostname: e.hostname,
				mac: e.mac,
				cat_name: e.cat_name,
				app_name: e.app_name,
				app_label: auditLabel(e, self._l7LabelFn),
				action_val: e.action_val,
				value: e.value,
				detail: auditDetailText(e)
			};
		});
		try {
			if (fmt === 'json') {
				var payload = {
					exported_at: new Date(now).toISOString(),
					source: 'luci-app-zte-sqm',
					filters: {
						query: safeText(self.l7LogQuery, 80),
						event: self.l7LogEvent || 'all',
						range: self.l7LogRange || 'all'
					},
					count: rows.length,
					events: rows
				};
				_downloadText('zte-sqm-l7-audit-' + fmtDateStamp(new Date(now)) + '.json',
					'application/json;charset=utf-8', JSON.stringify(payload, null, 2));
			} else {
				var cols = [ 'observed_at_approx', 'age_sec', 'event', 'event_label', 'hostname', 'mac',
					'cat_name', 'app_name', 'app_label', 'action_val', 'value', 'detail' ];
				var lines = [ cols.join(',') ];
				rows.forEach(function(r) {
					lines.push(cols.map(function(c) { return _csvCell(r[c]); }).join(','));
				});
				_downloadText('zte-sqm-l7-audit-' + fmtDateStamp(new Date(now)) + '.csv',
					'text/csv;charset=utf-8', '\ufeff' + lines.join('\r\n') + '\r\n');
			}
		} catch (err) {
			ui.addNotification(null, E('p', {}, [ txt(_('Export failed:') + (err && err.message ? err.message : String(err))) ]), 'danger');
		}
	}
};

function _csvCell(v) {
	var s = String(v === null || v === undefined ? '' : v).replace(/\r?\n/g, ' ');
	/* Neutralise spreadsheet formulas before quoting. */
	if (/^[=+\-@\t\r]/.test(s))
		s = "'" + s;
	if (/[",]/.test(s))
		s = '"' + s.replace(/"/g, '""') + '"';
	return s;
}

function _downloadText(filename, mime, content) {
	var blob = new Blob([ content ], { type: mime });
	var url = URL.createObjectURL(blob);
	var a = document.createElement('a');
	a.href = url;
	a.download = filename;
	a.style.display = 'none';
	document.body.appendChild(a);
	a.click();
	try { document.body.removeChild(a); } catch (e) {}
	setTimeout(function() {
		try { URL.revokeObjectURL(url); } catch (e) {}
	}, 600);
}

return baseclass.extend({ methods: methods });
