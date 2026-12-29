'use strict';
'require baseclass';
'require ui';
'require uci';
'require zte-sqm.common as sqmCommon';

/*
 * Modern device list + per-device quick action panel.
 *
 * Everything here builds on the existing SQM data model:
 *   - host-limit set/del          -> per-device NPU hardware token bucket
 *   - config mac_policy           -> whole-device block / timed block / low rules
 *   - browser localStorage        -> per-device "online reminder" preference
 * No new backend command or UCI schema is introduced, so the classic
 * panels, policy editor and CLI keep working unchanged.
 */

var fmtBytes = sqmCommon.fmtBytes;
var fmtKbps = sqmCommon.fmtKbps;

var STORAGE_ALERTS = 'zte-sqm.online-alerts.v1';
var ACTIVE_IDLE_SEC = 180;

var WEEKDAYS = [
	{ val: '1', label: _('Mon') },
	{ val: '2', label: _('Tue') },
	{ val: '3', label: _('Wed') },
	{ val: '4', label: _('Thu') },
	{ val: '5', label: _('Fri') },
	{ val: '6', label: _('Sat') },
	{ val: '0', label: _('Sun') }
];
var ALL_DAYS = [ '0', '1', '2', '3', '4', '5', '6' ];

var SVG_NS = 'http://www.w3.org/2000/svg';
var ICON_SHAPES = {
	all: [
		['circle', { cx: '12', cy: '5', r: '2.1' }],
		['circle', { cx: '5', cy: '18', r: '2.1' }],
		['circle', { cx: '19', cy: '18', r: '2.1' }],
		['path', { d: 'M12 7.2v3.4M10.2 11.2 6.2 16M13.8 11.2l4 4.8' }]
	],
	unknown: [
		['rect', { x: '4', y: '3', width: '16', height: '18', rx: '3' }],
		['path', { d: 'M9 18h6' }]
	],
	phone: [
		['rect', { x: '7', y: '2.5', width: '10', height: '19', rx: '2.5' }],
		['path', { d: 'M10.5 5.5h3M11 18.6h2' }]
	],
	tablet: [
		['rect', { x: '4', y: '3', width: '16', height: '18', rx: '2.5' }],
		['path', { d: 'M10.5 18h3' }]
	],
	laptop: [
		['rect', { x: '4', y: '5', width: '16', height: '10.5', rx: '1.8' }],
		['path', { d: 'M2.5 18.5h19l-1.4-3H3.9z' }]
	],
	desktop: [
		['rect', { x: '3', y: '4', width: '18', height: '12', rx: '2' }],
		['path', { d: 'M8 20h8M12 16v4' }]
	],
	tv: [
		['rect', { x: '3', y: '5', width: '18', height: '12', rx: '2' }],
		['path', { d: 'M8 21h8M12 17v4M8 5l2-2.5M16 5l-2-2.5' }]
	],
	camera: [
		['path', { d: 'M4 7.5h4.5L10 5h4l1.5 2.5H20v11H4z' }],
		['circle', { cx: '12', cy: '13', r: '3.2' }]
	],
	router: [
		['rect', { x: '3', y: '13', width: '18', height: '6', rx: '2' }],
		['path', { d: 'M7 16h.01M10 16h.01M8 13V8M16 13V8M6.5 6.2a7.7 7.7 0 0 1 11 0M9 8.8a4.2 4.2 0 0 1 6 0' }]
	],
	iot: [
		['path', { d: 'M9 3v5M15 3v5M6.5 8h11v4a5.5 5.5 0 0 1-11 0z' }],
		['path', { d: 'M12 17.5V21' }]
	],
	game: [
		['path', { d: 'M7.5 8h9a4.5 4.5 0 0 1 4.4 5.4l-.7 3a2.4 2.4 0 0 1-4.2 1L14.5 16h-5L8 17.4a2.4 2.4 0 0 1-4.2-1l-.7-3A4.5 4.5 0 0 1 7.5 8z' }],
		['path', { d: 'M8 11.5h2.5M9.2 10.2v2.6M15 11.5h.01M17 12.8h.01' }]
	],
	printer: [
		['path', { d: 'M7 8V3.5h10V8M7 17H4.5V9.5h15V17H17' }],
		['rect', { x: '7', y: '14', width: '10', height: '6.5', rx: '1' }],
		['path', { d: 'M17 11.5h.01' }]
	],
	speaker: [
		['rect', { x: '6', y: '2.5', width: '12', height: '19', rx: '3' }],
		['circle', { cx: '12', cy: '14.5', r: '3.2' }],
		['circle', { cx: '12', cy: '7', r: '1.1' }]
	],
	nas: [
		['rect', { x: '4', y: '3', width: '16', height: '18', rx: '2' }],
		['path', { d: 'M8 8h8M8 12h8M8 16h5' }],
		['path', { d: 'M17 15.5h.01M17 19h.01' }]
	],
	gauge: [
		['path', { d: 'M4.5 17a8.5 8.5 0 1 1 15 0' }],
		['path', { d: 'M12 13.5 16 9' }],
		['circle', { cx: '12', cy: '14', r: '1.2' }]
	],
	clock: [
		['circle', { cx: '12', cy: '12', r: '8.5' }],
		['path', { d: 'M12 7.5V12l3 2' }]
	],
	bell: [
		['path', { d: 'M18 15.5H6l1.4-1.8V10a4.6 4.6 0 0 1 9.2 0v3.7z' }],
		['path', { d: 'M4.5 18.5h15M10 21h4' }]
	],
	block: [
		['circle', { cx: '12', cy: '12', r: '8.5' }],
		['path', { d: 'M8 12h8' }]
	],
	chevron: [
		['path', { d: 'M9 6l6 6-6 6' }]
	],
	back: [
		['path', { d: 'M15 5l-7 7 7 7' }]
	],
	close: [
		['path', { d: 'M6 6l12 12M18 6L6 18' }]
	],
	search: [
		['circle', { cx: '10.5', cy: '10.5', r: '6.5' }],
		['path', { d: 'M15.5 15.5 21 21' }]
	],
	sliders: [
		['path', { d: 'M4 7h10M18 7h2M4 17h2M10 17h10' }],
		['circle', { cx: '16', cy: '7', r: '2' }],
		['circle', { cx: '8', cy: '17', r: '2' }]
	]
};

function isModalOpen() {
	return typeof document !== 'undefined' && !!document.body &&
		document.body.classList.contains('modal-overlay-active');
}

function iconSvg(name, size) {
	var el = document.createElementNS(SVG_NS, 'svg');
	var s = String(size || 20);
	el.setAttribute('viewBox', '0 0 24 24');
	el.setAttribute('width', s);
	el.setAttribute('height', s);
	el.setAttribute('fill', 'none');
	el.setAttribute('stroke', 'currentColor');
	el.setAttribute('stroke-width', '1.8');
	el.setAttribute('stroke-linecap', 'round');
	el.setAttribute('stroke-linejoin', 'round');
	el.setAttribute('aria-hidden', 'true');
	el.setAttribute('class', 'zsqm-ico');
	var shapes = ICON_SHAPES[name] || ICON_SHAPES.unknown;
	for (var i = 0; i < shapes.length; i++) {
		var child = document.createElementNS(SVG_NS, shapes[i][0]);
		var attrs = shapes[i][1];
		var keys = Object.keys(attrs);
		for (var j = 0; j < keys.length; j++)
			child.setAttribute(keys[j], attrs[keys[j]]);
		el.appendChild(child);
	}
	return el;
}

function ciStr(v) {
	return String(v == null ? '' : v).trim().toLowerCase();
}

function splitTokens(v) {
	if (Array.isArray(v))
		v = v.join(',');
	return String(v == null ? '' : v).split(/[\s,]+/).filter(Boolean);
}

function pad2(n) {
	return (n < 10 ? '0' : '') + n;
}

function normTime(v, fallback) {
	var s = String(v == null ? '' : v).trim();
	var m = /^(\d{1,2}):(\d{2})$/.exec(s);
	if (!m)
		return fallback;
	var h = parseInt(m[1], 10), mi = parseInt(m[2], 10);
	if (!isFinite(h) || !isFinite(mi) || h < 0 || h > 24 || mi < 0 || mi > 59)
		return fallback;
	if (h === 24 && mi !== 0)
		return fallback;
	return pad2(h) + ':' + pad2(mi);
}

function parseDays(raw) {
	var s = ciStr(raw);
	var set = {};
	if (!s || s === 'all' || s === '*' || s === '7') {
		ALL_DAYS.forEach(function(d) { set[d] = true; });
		return set;
	}
	if (s === 'weekdays' || s === 'workdays') {
		[ '1', '2', '3', '4', '5' ].forEach(function(d) { set[d] = true; });
		return set;
	}
	if (s === 'weekend' || s === 'weekends') {
		[ '0', '6' ].forEach(function(d) { set[d] = true; });
		return set;
	}
	splitTokens(raw).forEach(function(t) {
		var n = parseInt(t, 10);
		if (t === '7')
			n = 0;
		if (n >= 0 && n <= 6)
			set[String(n)] = true;
	});
	// Empty / malformed weekdays fall back to "every day" (same as backend).
	if (!Object.keys(set).length)
		ALL_DAYS.forEach(function(d) { set[d] = true; });
	return set;
}

function daysAll(set) {
	return ALL_DAYS.every(function(d) { return !!set[d]; });
}

function daysText(set) {
	var picked = WEEKDAYS.filter(function(w) { return !!set[w.val]; });
	if (picked.length === 7)
		return _('Daily');
	if (picked.length === 5 && [ '1', '2', '3', '4', '5' ].every(function(d) { return !!set[d]; }))
		return _('Weekdays');
	if (picked.length === 2 && set['0'] && set['6'])
		return _('Weekends');
	if (!picked.length)
		return _('Not selected');
	return picked.map(function(w) { return w.label; }).join(_('、'));
}

function fmtIdle(sec) {
	var s = Math.max(0, Math.floor(Number(sec) || 0));
	if (s < 60)
		return s + ' ' + _('s ago');
	if (s < 3600)
		return Math.floor(s / 60) + ' ' + _('min ago');
	if (s < 86400)
		return Math.floor(s / 3600) + ' ' + _('hours ago');
	return Math.floor(s / 86400) + ' ' + _('days ago');
}

function clientActive(c) {
	if (!c || !c.mac || c.mac === 'ALL')
		return false;
	var idle = Number(c.idle_sec);
	if (!isFinite(idle) || idle < 0)
		return true;
	return idle <= ACTIVE_IDLE_SEC;
}

function guessKind(c) {
	if (!c || c.mac === 'ALL')
		return 'all';
	var h = ciStr((c.hostname || '') + ' ' + (c.name || ''));
	if (/iphone|ipad|ios|android|mobile|phone|手机|galaxy|pixel|oneplus|meizu|荣耀|华为手机|小米手机/.test(h)) {
		return /ipad|tablet|\bpad\b/.test(h) ? 'tablet' : 'phone';
	}
	if (/camera|cam\b|ipc|萤石|ezviz|dahua|hikvision|\bhik|tapo|摄像头|监控/.test(h))
		return 'camera';
	if (/printer|打印/.test(h))
		return 'printer';
	if (/nintendo|playstation|xbox|ps[45]\b|switch|game|游戏/.test(h))
		return 'game';
	if (/speaker|音箱|echo|homepod|小爱同学|soundbar/.test(h))
		return 'speaker';
	if (/\btv\b|television|电视|机顶盒|tvbox|投影/.test(h))
		return 'tv';
	if (/nas|synology|qnap|群晖|server/.test(h))
		return 'nas';
	if (/laptop|notebook|macbook|thinkpad|笔记本/.test(h))
		return 'laptop';
	if (/\bpc\b|desktop|windows|linux|电脑|workstation/.test(h))
		return 'desktop';
	if (/router|mesh|tplink|tp-link|zte|gateway|路由|网关/.test(h))
		return 'router';
	if (/esp\d*|tuya|iot|smart|sensor|plug|米家|插座|传感器/.test(h))
		return 'iot';
	return 'unknown';
}

function ratePair(up, down) {
	var u = Number(up) || 0, d = Number(down) || 0;
	return '↑ ' + (u > 0 ? fmtKbps(u) : _('Unlimited')) + ' · ↓ ' + (d > 0 ? fmtKbps(d) : _('Unlimited'));
}

function policySummaryText(item) {
	if (!item)
		return '';
	var when = '';
	if (!item.allDay)
		when = _('（') + daysText(item.days) + ' ' + item.start + '–' + item.end + _('）');
	return ratePair(item.up, item.down) + when;
}

function scheduleText(item) {
	if (!item)
		return _('Not set');
	return daysText(item.days) + ' ' + item.start + '–' + item.end;
}

function readAlerts() {
	try {
		if (typeof window === 'undefined' || !window.localStorage)
			return {};
		var raw = window.localStorage.getItem(STORAGE_ALERTS);
		if (!raw)
			return {};
		var parsed = JSON.parse(raw);
		return (parsed && typeof parsed === 'object' && !Array.isArray(parsed)) ? parsed : {};
	} catch (e) {
		return {};
	}
}

function writeAlerts(map) {
	try {
		if (typeof window === 'undefined' || !window.localStorage)
			return;
		window.localStorage.setItem(STORAGE_ALERTS, JSON.stringify(map || {}));
	} catch (e) {}
}

function hasAlert(mac) {
	return !!readAlerts()[ciStr(mac)];
}

function errorMsg(err) {
	return (err && err.message) ? err.message : String(err || _('Unknown error'));
}

var methods = {
	getDeviceQuickState: function(mac) {
		var self = this;
		var macL = ciStr(mac);
		var clients = (self.lastMacSnap && self.lastMacSnap.clients) || [];
		var client = null;
		clients.forEach(function(c) {
			if (!client && c && ciStr(c.mac) === macL)
				client = c;
		});
		var ip = client ? String(client.ip || '') : '';
		var policies = uci.sections('sqm-npu', 'mac_policy') || [];
		var allDayBlocks = [], schedules = [], lowWhole = [], others = 0;

		policies.forEach(function(sec) {
			if (!sec || ciStr(sec.mac) !== macL)
				return;
			if (String(sec.enabled == null ? '' : sec.enabled) === '0')
				return;
			var cats = splitTokens(sec.cats);
			var apps = splitTokens(sec.apps);
			var scopeWhole = !cats.length && !apps.length;
			var quotaNone = !((Number(sec.quota_min) || 0) > 0 || (Number(sec.quota_mb) || 0) > 0);
			var mode = ciStr(sec.mode) || 'block';
			var isBlock = (mode === 'block' || mode === 'drop');
			var isLow = (mode === 'low' || mode === 'throttle');
			var days = parseDays(sec.weekdays);
			var st = normTime(sec.start_time, '00:00');
			var en = normTime(sec.end_time, '24:00');
			var allDay = (st === '00:00') && (en === '24:00' || en === '00:00') && daysAll(days);
			var item = {
				sid: sec['.name'],
				name: String(sec.name || ''),
				mode: mode,
				days: days,
				start: st,
				end: en,
				allDay: allDay,
				up: Number(sec.up_kbps) || 0,
				down: Number(sec.down_kbps) || 0,
				raw: sec
			};
			if (scopeWhole && quotaNone && isBlock) {
				if (allDay)
					allDayBlocks.push(item);
				else
					schedules.push(item);
			} else if (scopeWhole && quotaNone && isLow) {
				lowWhole.push(item);
			} else {
				others++;
			}
		});

		var host = null;
		(uci.sections('sqm-npu', 'host_limit') || []).forEach(function(sec) {
			if (host || !sec)
				return;
			var sm = ciStr(sec.mac);
			var sip = String(sec.ip || '').trim();
			if ((sm && sm === macL) || (!sm && ip && sip === ip)) {
				var up = Number(sec.up_kbps) || 0;
				var dn = Number(sec.down_kbps) || 0;
				if (up > 0 || dn > 0)
					host = { sid: sec['.name'], up: up, down: dn, ip: sip || ip };
			}
		});
		if (!host) {
			var hls = (self.lastStatus && self.lastStatus.host_limits) || [];
			hls.forEach(function(h) {
				if (host || !h || ciStr(h.mac) !== macL)
					return;
				var up = Number(h.up_kbps) || 0;
				var dn = Number(h.down_kbps) || 0;
				if (up > 0 || dn > 0)
					host = { sid: '', up: up, down: dn, ip: String(h.ip || ip) };
			});
		}

		var tracking = hasAlert(macL);
		return {
			mac: macL,
			client: client,
			ip: ip,
			host: host,
			allDayBlocks: allDayBlocks,
			schedules: schedules,
			lowWhole: lowWhole,
			others: others,
			tracking: tracking,
			blocked: allDayBlocks.length > 0 || (client && client.policy === 'block'),
			limited: !!host || lowWhole.length > 0 || (client && client.policy === 'low')
		};
	},

	findMacClient: function(mac) {
		var macL = ciStr(mac);
		var clients = (this.lastMacSnap && this.lastMacSnap.clients) || [];
		for (var i = 0; i < clients.length; i++) {
			if (clients[i] && ciStr(clients[i].mac) === macL)
				return clients[i];
		}
		return null;
	},

	buildDeviceBadges: function(c, st) {
		var out = [];
		if (!c || c.mac === 'ALL')
			return out;
		st = st || {};
		var blocked = (c.policy === 'block') || (st.allDayBlocks && st.allDayBlocks.length > 0);
		var limited = (c.policy === 'low') || st.host || (st.lowWhole && st.lowWhole.length > 0);
		if (blocked)
			out.push(E('span', { 'class': 'zsqm-badge zsqm-b-blk', 'title': _('Device blocked') }, _('Blocked')));
		else if (st.schedules && st.schedules.length)
			out.push(E('span', { 'class': 'zsqm-badge zsqm-b-info', 'title': _('Scheduled block:') + scheduleText(st.schedules[0]) }, _('Scheduled block')));
		if (limited)
			out.push(E('span', { 'class': 'zsqm-badge zsqm-b-low', 'title': _('Device rate limit active') }, _('Limited')));
		if (c.quota_hit)
			out.push(E('span', { 'class': 'zsqm-badge zsqm-b-low', 'title': _('Daily quota hit') }, _('Quota hit')));
		if (c.is_pcdn)
			out.push(E('span', { 'class': 'zsqm-badge zsqm-b-blk', 'title': _('High-upload PCDN') }, 'PCDN'));
		if (c.is_p2p)
			out.push(E('span', { 'class': 'zsqm-badge zsqm-b-p2p', 'title': _('P2P active') }, 'P2P'));
		if (!out.length && c.policy === 'vip')
			out.push(E('span', { 'class': 'zsqm-badge zsqm-b-vip' }, 'VIP'));
		if (!out.length && c.policy === 'queue')
			out.push(E('span', { 'class': 'zsqm-badge zsqm-b-vip' }, _('Queue pinned')));
		return out.slice(0, 3);
	},

	buildDeviceCard: function(c) {
		var self = this;
		var isAll = (c.mac === 'ALL');
		var sel = (c.mac === self.selectedMac);
		var st = isAll ? null : self.getDeviceQuickState(c.mac);
		var online = isAll ? true : clientActive(c);
		var kind = isAll ? 'all' : guessKind(c);
		var badges = self.buildDeviceBadges(c, st);
		var name = isAll ? _('All clients') : (c.hostname || c.ip || c.mac);
		var sub = isAll ? (c.ip || '') : ((c.ip || _('No IP')) + ' · ' + c.mac);
		var tot = (Number(c.rx_bytes) || 0) + (Number(c.tx_bytes) || 0);
		var restricted = !isAll && (!!c.policy && c.policy !== 'none' || !!c.quota_hit || !!c.is_pcdn || !!c.is_p2p ||
			(st && (st.host || st.allDayBlocks.length || st.schedules.length || st.lowWhole.length || st.others > 0)));
		var search = [ name, c.hostname || '', c.ip || '', c.mac || '' ].join(' ').toLowerCase();
		var cls = 'zsqm-dev-item' + (sel ? ' is-selected' : '') + (isAll ? ' is-all' : '') +
			(online ? ' is-active' : ' is-idle') + (st && st.allDayBlocks && st.allDayBlocks.length ? ' is-blocked' : '');

		var onActivate = function() {
			self.selectedMac = c.mac;
			self.refreshActiveView();
			if (!isAll)
				self.openDeviceQuickPanel(c);
		};

		var avatarKids = [ iconSvg(kind, isAll ? 21 : 22) ];
		if (st && st.tracking)
			avatarKids.push(E('span', { 'class': 'zsqm-dev-bell', 'title': _('Online alert enabled') }, [ iconSvg('bell', 10) ]));

		return E('div', {
			'class': cls,
			'data-mac': c.mac,
			'data-active': online ? '1' : '0',
			'data-restricted': restricted ? '1' : '0',
			'data-search': search,
			'role': 'button',
			'tabindex': '0',
			'title': isAll ? _('View all clients summary') : _('Open device quick actions'),
			'click': onActivate,
			'keydown': function(ev) {
				if (ev.key === 'Enter' || ev.key === ' ') {
					ev.preventDefault();
					onActivate();
				}
			}
		}, [
			E('div', { 'class': 'zsqm-dev-avatar kind-' + kind }, avatarKids),
			E('div', { 'class': 'zsqm-dev-body' }, [
				E('div', { 'class': 'zsqm-dev-top' }, [
					E('span', { 'class': 'zsqm-dev-name', 'title': name }, [ name ]),
					E('span', {
						'class': 'zsqm-dev-status-dot' + (online ? ' is-on' : ''),
						'title': isAll ? _('Summary') : (online ? _('Active') : _('Idle'))
					}),
					badges.length ? E('span', { 'class': 'zsqm-dev-badges' }, badges) : ''
				]),
				E('div', { 'class': 'zsqm-dev-sub', 'title': sub }, [ sub ]),
				E('div', { 'class': 'zsqm-dev-foot' }, [
					E('span', { 'class': 'zsqm-dev-rxtx' }, [ '↓ ' + fmtBytes(c.rx_bytes) + ' · ↑ ' + fmtBytes(c.tx_bytes) ]),
					E('strong', { 'class': 'zsqm-dev-tot' }, [ fmtBytes(tot) ])
				])
			]),
			!isAll ? E('span', { 'class': 'zsqm-dev-chev' }, [ iconSvg('chevron', 15) ]) : ''
		]);
	},

	buildDeviceListSection: function(allEntry, orderedClients) {
		var self = this;
		if (self.devQuery === undefined)
			self.devQuery = '';
		if (!self.devFilter)
			self.devFilter = 'all';

		var listEl = E('div', { 'class': 'zsqm-dev-list' });
		var countEl = E('span', { 'class': 'zsqm-dev-count' });
		var searchIn = E('input', {
			'class': 'zsqm-dev-search-input',
			'type': 'search',
			'placeholder': _('Search device name, IP or MAC'),
			'value': self.devQuery,
			'input': function(ev) {
				self.devQuery = ev.target.value || '';
				self.applyDeviceListFilter(listEl, countEl);
			}
		});
		var filterDefs = [
			{ id: 'all', label: _('All') },
			{ id: 'active', label: _('Active') },
			{ id: 'restricted', label: _('Managed') }
		];
		var chipBtns = {};
		var filters = E('div', { 'class': 'zsqm-dev-filters' }, filterDefs.map(function(fd) {
			var btn = E('button', {
				'type': 'button',
				'class': 'zsqm-dev-filter' + (self.devFilter === fd.id ? ' is-active' : ''),
				'click': function() {
					self.devFilter = fd.id;
					Object.keys(chipBtns).forEach(function(k) {
						chipBtns[k].classList.toggle('is-active', k === fd.id);
					});
					self.applyDeviceListFilter(listEl, countEl);
				}
			}, fd.label);
			chipBtns[fd.id] = btn;
			return btn;
		}).concat([ countEl ]));

		var toolbar = E('div', { 'class': 'zsqm-dev-toolbar' }, [
			E('div', { 'class': 'zsqm-dev-search' }, [
				E('span', { 'class': 'zsqm-dev-search-ico' }, [ iconSvg('search', 15) ]),
				searchIn
			]),
			filters
		]);

		var cards = [ allEntry ].concat(orderedClients || []).map(function(c) {
			return self.buildDeviceCard(c);
		});
		cards.forEach(function(card) { listEl.appendChild(card); });
		self.applyDeviceListFilter(listEl, countEl);
		return { toolbar: toolbar, list: listEl };
	},

	applyDeviceListFilter: function(listEl, countEl) {
		if (!listEl)
			return;
		var q = String(this.devQuery || '').trim().toLowerCase();
		var filter = this.devFilter || 'all';
		var cards = Array.prototype.slice.call(listEl.querySelectorAll('.zsqm-dev-item'));
		var shown = 0;
		cards.forEach(function(card) {
			var s = card.getAttribute('data-search') || '';
			var okQ = !q || s.indexOf(q) >= 0;
			var okF = (filter === 'all') ||
				(filter === 'active' && card.getAttribute('data-active') === '1') ||
				(filter === 'restricted' && card.getAttribute('data-restricted') === '1');
			var ok = okQ && okF;
			card.style.display = ok ? '' : 'none';
			if (ok)
				shown++;
		});
		if (countEl)
			countEl.textContent = shown + ' / ' + cards.length;
	},

	deviceWarnReadOnly: function(inlineEl) {
		var msg = _('This account is read-only and cannot change device policies.');
		if (typeof this.setFeedback === 'function')
			this.setFeedback('warn', _('This account is read-only'), _('Ask an administrator for write access before making changes.'));
		this.refreshActiveView(true);
		if (inlineEl) {
			if (inlineEl.classList && inlineEl.classList.contains('zsqm-qp-notice'))
				inlineEl.className = 'zsqm-qp-notice is-warn';
			inlineEl.textContent = msg;
			inlineEl.style.display = '';
			return;
		}
		if (!isModalOpen()) {
			try {
				ui.addTimeLimitedNotification(null, E('p', {}, [ msg ]), 3000, 'warning');
			} catch (e) {}
		}
	},

	backToQuickPanel: function(mac, notice) {
		var self = this;
		self._quickModalSeq = (self._quickModalSeq || 0) + 1;
		ui.hideModal();
		var cl = self.findMacClient(mac);
		if (!cl)
			cl = { mac: mac, hostname: '', ip: '' };
		self.openDeviceQuickPanel(cl, notice);
	},

	revertSqmUci: function() {
		try {
			if (typeof uci.unload === 'function')
				uci.unload('sqm-npu');
			if (typeof uci.load === 'function')
				return Promise.resolve(uci.load('sqm-npu')).catch(function() {});
		} catch (e) {}
		return Promise.resolve();
	},

	refreshQuickState: function() {
		var self = this;
		var snapArgs = (typeof self.buildMacSnapArgs === 'function') ? self.buildMacSnapArgs() : ['mac-snap'];
		return Promise.all([
			self.execJsonStrict(['status']).catch(function() { return null; }),
			self.execJson(snapArgs, self.lastMacSnap || { clients: [], rules: [] })
		]).then(function(res) {
			/* Invalidate any poll request started before this read so a
			 * stale status snapshot can never overwrite the fresh one. */
			self.panelReqSeq++;
			if (res[0] && typeof res[0] === 'object')
				self.lastStatus = res[0];
			if (res[1] && typeof res[1] === 'object') {
				self.lastMacSnap = res[1];
				self.processOnlineEvents(res[1]);
			}
			self.lastRefreshTs = Date.now();
			self.pollError = '';
			if (self.dashRoot)
				self.refreshActiveView(true);
		}).catch(function() {});
	},

	reopenQuickPanel: function(mac, notice, seq) {
		var self = this;
		return self.refreshQuickState().then(function() {
			if ((seq && seq !== self._quickModalSeq) || isModalOpen())
				return;
			var cl = self.findMacClient(mac);
			if (!cl)
				cl = { mac: mac, hostname: '', ip: '' };
			self.openDeviceQuickPanel(cl, notice);
		});
	},

	buildQuickNoticeFromFeedback: function(okMsg) {
		var fb = this.lastFeedback;
		if (fb && (fb.level === 'danger' || fb.level === 'err')) {
			var errTxt = fb.detail ? (fb.title + _('：') + fb.detail) : fb.title;
			return { level: 'err', text: errTxt };
		}
		if (fb && fb.level === 'warn') {
			var warnTxt = fb.detail ? (fb.title + _('：') + fb.detail) : fb.title;
			return { level: 'warn', text: warnTxt };
		}
		return okMsg ? { level: 'ok', text: okMsg } : null;
	},

	runQuickCtl: function(args, okMsg, verifyOpts, mac, inlineEl) {
		var self = this;
		if (self.isReadOnly()) {
			self.deviceWarnReadOnly(inlineEl);
			return Promise.resolve();
		}
		var seq = (self._quickModalSeq = (self._quickModalSeq || 0) + 1);
		var ctlOpts = verifyOpts ? Object.assign({}, verifyOpts, { quietToast: true }) : { quietToast: true };
		ui.hideModal();
		return Promise.resolve(self.runCtlAndRefresh(args, okMsg, ctlOpts)).then(function() {
			return self.reopenQuickPanel(mac, self.buildQuickNoticeFromFeedback(okMsg), seq);
		});
	},

	runQuickPolicy: function(mutator, okMsg, mac, inlineEl, onRevert) {
		var self = this;
		if (self.isReadOnly()) {
			if (typeof onRevert === 'function')
				onRevert();
			self.deviceWarnReadOnly(inlineEl);
			return Promise.resolve(false);
		}
		var seq = (self._quickModalSeq = (self._quickModalSeq || 0) + 1);
		try {
			mutator();
		} catch (err) {
			var mutMsg = _('Failed to save policy:') + errorMsg(err);
			if (typeof onRevert === 'function')
				onRevert();
			if (typeof self.setFeedback === 'function')
				self.setFeedback('danger', _('Failed to save policy'), errorMsg(err));
			return self.revertSqmUci().then(function() {
				if (inlineEl) {
					if (inlineEl.classList && inlineEl.classList.contains('zsqm-qp-notice'))
						inlineEl.className = 'zsqm-qp-notice is-err';
					inlineEl.textContent = mutMsg;
					inlineEl.style.display = '';
				} else if (seq === self._quickModalSeq) {
					self.backToQuickPanel(mac, { level: 'err', text: mutMsg });
				}
				return false;
			});
		}
		ui.hideModal();
		var notice = null;
		var ok = false;
		return self.commitSqmUci().then(function() {
			return self.runCtlAndRefresh(['apply'], okMsg, { quietToast: true });
		}).then(function() {
			notice = self.buildQuickNoticeFromFeedback(okMsg);
			ok = !notice || notice.level !== 'err';
		}).catch(function(err) {
			var errText = errorMsg(err);
			if (typeof self.setFeedback === 'function')
				self.setFeedback('danger', _('Failed to save policy'), errText);
			notice = { level: 'err', text: _('Failed to save policy:') + errText };
			return self.revertSqmUci();
		}).then(function() {
			return self.reopenQuickPanel(mac, notice, seq);
		}).then(function() {
			return ok;
		});
	},

	handleOnlineAlertToggle: function(mac, want) {
		var macL = ciStr(mac);
		var map = readAlerts();
		var cl = this.findMacClient(macL);
		var online = cl ? clientActive(cl) : false;
		var msg = '';
		if (want) {
			map[macL] = 1;
			try {
				if (typeof Notification !== 'undefined' &&
				    Notification.permission === 'default' &&
				    typeof Notification.requestPermission === 'function')
					Notification.requestPermission();
			} catch (e) {}
			if (!this._devOnlineMap)
				this._devOnlineMap = {};
			// Remember the current state so enabling on an active device
			// does not fire an immediate "came online" reminder.
			this._devOnlineMap[macL] = online;
			var grantHint = (typeof Notification !== 'undefined' && Notification.permission === 'granted')
				? _('System notifications are enabled')
				: _('Currently shown as an in-page notice only; enable system notifications for background alerts');
			msg = _('Online alert enabled:') + ((cl && (cl.hostname || cl.ip)) || macL) + ' ' + _('notifies you when it comes back online ·') + ' ' + grantHint;
		} else {
			delete map[macL];
			msg = _('Online alert disabled');
		}
		writeAlerts(map);
		if (this.dashRoot && typeof this.refreshActiveView === 'function')
			this.refreshActiveView(true);
		return { enabled: !!map[macL], text: msg };
	},

	notifyDeviceOnline: function(c) {
		if (!c || !c.mac)
			return;
		var macL = ciStr(c.mac);
		var name = c.hostname || c.ip || c.mac;
		var detail = name + (c.ip ? (' · ' + c.ip) : '');
		try {
			if (typeof Notification !== 'undefined' && Notification.permission === 'granted') {
				// eslint-disable-next-line no-new
				new Notification(_('Online alert'), {
					body: detail + ' ' + _('is back online'),
					tag: 'zsqm-online-' + macL
				});
			}
		} catch (e) {}
		if (typeof this.setFeedback === 'function')
			this.setFeedback('ok', _('Online alert'), detail + ' ' + _('is back online'));
	},

	processOnlineEvents: function(snap) {
		var self = this;
		var clients = (snap && Array.isArray(snap.clients)) ? snap.clients : [];
		var alerts = readAlerts();
		var state = self._devOnlineMap;
		var init = false;
		if (!state) {
			state = self._devOnlineMap = {};
			init = true;
		}
		var seen = {};
		clients.forEach(function(c) {
			if (!c || !c.mac || c.mac === 'ALL')
				return;
			var m = ciStr(c.mac);
			var nowOn = clientActive(c);
			seen[m] = true;
			var prev = state[m];
			if (!init && alerts[m] && prev === false && nowOn)
				self.notifyDeviceOnline(c);
			state[m] = nowOn;
		});
		Object.keys(state).forEach(function(m) {
			if (!seen[m])
				state[m] = false;
		});
	},

	openDeviceQuickPanel: function(c, notice) {
		var self = this;
		if (!c || !c.mac || c.mac === 'ALL')
			return;
		self._quickModalSeq = (self._quickModalSeq || 0) + 1;
		var latest = self.findMacClient(c.mac) || c;
		var mac = String(latest.mac || '').toLowerCase();
		var name = latest.hostname || latest.ip || latest.mac;
		var state = self.getDeviceQuickState(mac);
		var online = clientActive(latest);
		var kind = guessKind(latest);
		var ro = self.isReadOnly();
		var hostText = state.host ? ratePair(state.host.up, state.host.down) : (state.lowWhole.length ? _('policy limit') + ' ' + ratePair(state.lowWhole[0].up, state.lowWhole[0].down) : _('Not set'));
		var schedText = state.schedules.length ? (scheduleText(state.schedules[0]) + (state.schedules.length > 1 ? (' ' + _('and') + ' ' + state.schedules.length + ' ' + _('items')) : '')) : _('Not set');
		var blockOn = state.allDayBlocks.length > 0;
		var tracking = state.tracking;
		var idle = Number(latest.idle_sec);
		var statusText = online ? _('Online / active') : (_('idle · last active') + ' ' + fmtIdle(isFinite(idle) ? idle : 0));
		var totalBytes = (Number(latest.rx_bytes) || 0) + (Number(latest.tx_bytes) || 0);

		var bellEl = E('span', {
			'class': 'zsqm-qp-avatar-bell',
			'title': _('Online alert enabled'),
			'style': tracking ? '' : 'display:none;'
		}, [ iconSvg('bell', 12) ]);

		var noticeEl = E('div', {
			'class': 'zsqm-qp-notice' + (notice && notice.level ? (' is-' + notice.level) : ''),
			'style': (notice && notice.text) ? '' : 'display:none;'
		}, (notice && notice.text) ? [ notice.text ] : []);

		var showInlineNotice = function(level, text) {
			noticeEl.className = 'zsqm-qp-notice' + (level ? (' is-' + level) : '');
			noticeEl.textContent = text || '';
			noticeEl.style.display = text ? '' : 'none';
		};

		var badges = self.buildDeviceBadges(latest, state);
		var header = E('div', { 'class': 'zsqm-qp-hero' }, [
			E('div', { 'class': 'zsqm-qp-hero-top' }, [
				E('div', { 'class': 'zsqm-qp-avatar kind-' + kind + (online ? ' is-online' : '') }, [
					iconSvg(kind, 34),
					bellEl
				]),
				E('div', { 'class': 'zsqm-qp-titling' }, [
					E('div', { 'class': 'zsqm-qp-name', 'title': name }, [ name ]),
					E('div', { 'class': 'zsqm-qp-status' + (online ? ' is-on' : '') }, [
						E('span', { 'class': 'zsqm-qp-status-dot' }),
						E('span', {}, [ statusText ])
					]),
					badges.length ? E('div', { 'class': 'zsqm-qp-badges' }, badges) : ''
				]),
				E('button', { 'type': 'button', 'class': 'zsqm-qp-close', 'title': _('Close'), 'aria-label': _('Close'), 'click': ui.hideModal }, [ iconSvg('close', 17) ])
			]),
			E('div', { 'class': 'zsqm-qp-idrow' }, [
				E('span', { 'class': 'zsqm-qp-idchip' }, [ iconSvg('unknown', 12), E('span', {}, [ latest.ip || _('No IP') ]) ]),
				E('span', { 'class': 'zsqm-qp-idchip mono' }, [ iconSvg('router', 12), E('span', {}, [ latest.mac ]) ])
			]),
			E('div', { 'class': 'zsqm-qp-traffic' }, [
				E('div', { 'class': 'zsqm-qp-stat' }, [
					E('div', { 'class': 'zsqm-qp-stat-k' }, _('Received')),
					E('div', { 'class': 'zsqm-qp-stat-v' }, [ fmtBytes(latest.rx_bytes) ])
				]),
				E('div', { 'class': 'zsqm-qp-stat' }, [
					E('div', { 'class': 'zsqm-qp-stat-k' }, _('Sent')),
					E('div', { 'class': 'zsqm-qp-stat-v' }, [ fmtBytes(latest.tx_bytes) ])
				]),
				E('div', { 'class': 'zsqm-qp-stat' }, [
					E('div', { 'class': 'zsqm-qp-stat-k' }, _('Today total')),
					E('div', { 'class': 'zsqm-qp-stat-v' }, [ fmtBytes(totalBytes) ])
				])
			])
		]);

		var makeRow = function(icon, title, value, opts) {
			opts = opts || {};
			var open = opts.onClick;
			var kids = [
				E('span', { 'class': 'zsqm-qp-ico' }, [ iconSvg(icon, 21) ]),
				E('div', { 'class': 'zsqm-qp-row-main' }, [
					E('div', { 'class': 'zsqm-qp-row-title' }, [ title ]),
					opts.sub ? E('div', { 'class': 'zsqm-qp-row-sub' }, [ opts.sub ]) : ''
				]),
				E('div', { 'class': 'zsqm-qp-row-end' }, [
					E('span', { 'class': 'zsqm-qp-val' + (opts.active ? ' is-active' : '') + (value === _('Not set') ? ' is-empty' : '') }, [ value ]),
					E('span', { 'class': 'zsqm-qp-chev' }, [ iconSvg('chevron', 15) ])
				])
			];
			return E('div', {
				'class': 'zsqm-qp-row' + (open ? ' is-clickable' : '') + (opts.cls ? ' ' + opts.cls : ''),
				'role': open ? 'button' : null,
				'tabindex': open ? '0' : null,
				'click': open || null,
				'keydown': open ? function(ev) {
					if (ev.key === 'Enter' || ev.key === ' ') {
						ev.preventDefault();
						open();
					}
				} : null
			}, kids);
		};

		var makeSwitchRow = function(icon, title, checked, handler, opts) {
			opts = opts || {};
			return E('label', { 'class': 'zsqm-qp-row zsqm-qp-row-switch' + (opts.cls ? ' ' + opts.cls : '') + (opts.disabled ? ' is-disabled' : '') }, [
				E('span', { 'class': 'zsqm-qp-ico' }, [ iconSvg(icon, 21) ]),
				E('span', { 'class': 'zsqm-qp-row-main' }, [
					E('span', { 'class': 'zsqm-qp-row-title' }, [ title ]),
					opts.sub ? E('span', { 'class': 'zsqm-qp-row-sub' }, [ opts.sub ]) : ''
				]),
				E('span', { 'class': 'zsqm-switch' + (opts.switchCls ? ' ' + opts.switchCls : '') }, [
					E('input', {
						'type': 'checkbox',
						'class': 'zsqm-switch-input',
						'checked': checked ? 'checked' : null,
						'disabled': opts.disabled ? 'disabled' : null,
						'change': handler
					}),
					E('span', { 'class': 'zsqm-switch-track' }, [ E('span', { 'class': 'zsqm-switch-thumb' }) ])
				])
			]);
		};

		var rows = E('div', { 'class': 'zsqm-qp-list' }, [
			noticeEl,
			E('div', { 'class': 'zsqm-qp-section' }, [
				E('span', {}, _('Network')),
				E('span', { 'class': 'zsqm-qp-section-hint' }, _('Applies immediately'))
			]),
			makeRow('gauge', _('Device Limit'), hostText, {
				active: !!state.host || state.lowWhole.length > 0,
				sub: state.host ? _('NPU hardware token bucket · UL/DL limit') : (state.lowWhole.length ? _('Set by a control policy') : _('No UL/DL limit set')),
				onClick: function() { self.openQuickLimitSheet(latest); }
			}),
			makeRow('clock', _('Scheduled block'), schedText, {
				active: state.schedules.length > 0,
				sub: state.schedules.length ? _('Block the device network on a weekly schedule') : _('Block network on a fixed schedule'),
				onClick: function() { self.openQuickScheduleSheet(latest); }
			}),
			makeSwitchRow('bell', _('Online Alert'), tracking, function(ev) {
				var want = !!ev.target.checked;
				var res = self.handleOnlineAlertToggle(mac, want);
				bellEl.style.display = res.enabled ? '' : 'none';
				showInlineNotice('ok', res.text);
			}, {
				sub: _('Notify when the device comes back online')
			}),
			makeSwitchRow('block', _('One-Click Block'), blockOn, function(ev) {
				var want = !!ev.target.checked;
				if (ro) {
					ev.target.checked = !want;
					showInlineNotice('warn', _('This account is read-only and cannot change device policies.'));
					self.deviceWarnReadOnly(noticeEl);
					return;
				}
				if (want) {
					if (state.allDayBlocks.length) {
						ev.target.checked = true;
						return;
					}
					self.runQuickPolicy(function() {
						var sid = uci.add('sqm-npu', 'mac_policy');
						uci.set('sqm-npu', sid, 'name', name);
						uci.set('sqm-npu', sid, 'mac', mac);
						uci.set('sqm-npu', sid, 'enabled', '1');
						uci.set('sqm-npu', sid, 'mode', 'block');
						uci.set('sqm-npu', sid, 'target_queue', '1');
						uci.set('sqm-npu', sid, 'weekdays', 'all');
						uci.set('sqm-npu', sid, 'start_time', '00:00');
						uci.set('sqm-npu', sid, 'end_time', '24:00');
						uci.set('sqm-npu', sid, 'quic_fallback', '0');
						uci.set('sqm-npu', sid, 'block_doh', '0');
						[ 'cats', 'apps', 'quota_min', 'quota_mb' ].forEach(function(k) {
							uci.unset('sqm-npu', sid, k);
						});
					}, _('One-click block enabled: all traffic from this device is blocked immediately'), mac, noticeEl, function() {
						ev.target.checked = false;
					});
				} else {
					if (!state.allDayBlocks.length) {
						ev.target.checked = false;
						return;
					}
					self.runQuickPolicy(function() {
						state.allDayBlocks.forEach(function(sec) {
							uci.remove('sqm-npu', sec.sid);
						});
					}, _('One-click block removed; device connectivity restored'), mac, noticeEl, function() {
						ev.target.checked = true;
					});
				}
			}, {
				disabled: ro,
				sub: blockOn ? _('Device blocked at all times; effective immediately') : _('Block all traffic from this device (all hours)'),
				switchCls: 'zsqm-switch-danger'
			})
		]);

		var footKids = [];
		if (state.others > 0) {
			footKids.push(E('div', { 'class': 'zsqm-qp-other-note' }, [
				_('another') + ' ' + state.others + ' ' + _('application/category rate-limit or quota policies; manage them in the full policy view.')
			]));
		}
		if (ro)
			footKids.push(E('div', { 'class': 'zsqm-qp-ro-note' }, _('This account is read-only: device state and policies are visible but cannot be changed.')));
		footKids.push(E('div', { 'class': 'zsqm-qp-foot button-row' }, [
			E('button', {
				'type': 'button',
				'class': 'zsqm-qp-foot-btn primary',
				'click': ui.hideModal
			}, _('Done')),
			E('button', {
				'type': 'button',
				'class': 'zsqm-qp-foot-btn',
				'click': function() {
					ui.hideModal();
					self.openMacPolicyModal(latest.mac, latest.hostname || latest.ip);
				}
			}, [ iconSvg('sliders', 16), E('span', {}, _('Full Policies & Quotas')) ])
		]));

		ui.showModal(_('Client Quick Actions'), [
			E('div', { 'class': 'zsqm-quick-body' }, [
				header,
				rows,
				E('div', { 'class': 'zsqm-qp-footer' }, footKids)
			])
		], 'cbi-modal', 'zsqm-modal', 'zsqm-quick-modal');
	},

	openQuickLimitSheet: function(c) {
		var self = this;
		self._quickModalSeq = (self._quickModalSeq || 0) + 1;
		var mac = String(c.mac || '').toLowerCase();
		var name = c.hostname || c.ip || c.mac;
		var state = self.getDeviceQuickState(mac);
		var ro = self.isReadOnly();
		var curUp = state.host ? state.host.up : (state.lowWhole.length ? state.lowWhole[0].up : 0);
		var curDown = state.host ? state.host.down : (state.lowWhole.length ? state.lowWhole[0].down : 0);

		ui.hideModal();

		var upIn = E('input', {
			'class': 'zsqm-qp-input',
			'type': 'number',
			'min': '0',
			'step': '1',
			'inputmode': 'numeric',
			'placeholder': _('0 = unlimited uplink'),
			'value': String(curUp || 0),
			'disabled': ro ? 'disabled' : null
		});
		var downIn = E('input', {
			'class': 'zsqm-qp-input',
			'type': 'number',
			'min': '0',
			'step': '1',
			'inputmode': 'numeric',
			'placeholder': _('0 = unlimited downlink'),
			'value': String(curDown || 0),
			'disabled': ro ? 'disabled' : null
		});
		var errEl = E('div', { 'class': 'zsqm-qp-error', 'style': 'display:none;' });
		var presetDefs = [
			{ label: '5M / 50M', up: 5000, down: 50000 },
			{ label: '10M / 100M', up: 10000, down: 100000 },
			{ label: '20M / 200M', up: 20000, down: 200000 },
			{ label: '50M / 500M', up: 50000, down: 500000 }
		];
		var presetBtns = [];
		var syncPreset = function() {
			var u = parseInt(upIn.value, 10) || 0, d = parseInt(downIn.value, 10) || 0;
			presetBtns.forEach(function(item) {
				item.btn.classList.toggle('is-active', item.def.up === u && item.def.down === d);
			});
		};
		var presets = E('div', { 'class': 'zsqm-qp-presets' }, presetDefs.map(function(def) {
			var btn = E('button', {
				'type': 'button',
				'class': 'zsqm-qp-preset',
				'disabled': ro ? 'disabled' : null,
				'click': function() {
					upIn.value = String(def.up);
					downIn.value = String(def.down);
					errEl.style.display = 'none';
					syncPreset();
				}
			}, def.label);
			presetBtns.push({ btn: btn, def: def });
			return btn;
		}));
		upIn.addEventListener('input', syncPreset);
		downIn.addEventListener('input', syncPreset);
		syncPreset();

		var warnPolicy = '';
		if (state.lowWhole.length) {
			warnPolicy = E('div', { 'class': 'zsqm-qp-note' }, [
				E('div', { 'class': 'zsqm-qp-note-text' }, [
					_('detected whole-device policy limit') + ' ' + policySummaryText(state.lowWhole[0]) + _('(managed by a control policy). Quick limits write to a separate NPU host token bucket; click the button on the right to adjust the policy limit.')
				]),
				E('button', {
					'type': 'button',
					'class': 'zsqm-qp-note-btn',
					'click': function() {
						ui.hideModal();
						self.openMacPolicyModal(mac, name, state.lowWhole[0].sid);
					}
				}, _('Edit Policy Limit'))
			]);
		}

		var saveLimit = function() {
			errEl.style.display = 'none';
			if (ro) {
				self.deviceWarnReadOnly(errEl);
				return;
			}
			var rawUp = String(upIn.value == null ? '' : upIn.value).trim();
			var rawDn = String(downIn.value == null ? '' : downIn.value).trim();
			if ((rawUp !== '' && !/^\d+$/.test(rawUp)) || (rawDn !== '' && !/^\d+$/.test(rawDn))) {
				errEl.textContent = _('Enter a non-negative integer (kbit/s, 0 = unlimited).');
				errEl.style.display = '';
				return;
			}
			var up = rawUp === '' ? 0 : parseInt(rawUp, 10);
			var dn = rawDn === '' ? 0 : parseInt(rawDn, 10);
			if (up > 10000000 || dn > 10000000) {
				errEl.textContent = _('Limit too large (max 10000000 kbit/s).');
				errEl.style.display = '';
				return;
			}
			if (up === 0 && dn === 0) {
				if (state.host) {
					self.runQuickCtl(['host-limit', 'del', mac], _('Device limit removed for this client'), null, mac, errEl);
					return;
				}
				errEl.textContent = _('Set an uplink or downlink limit first (0 = unlimited in that direction).');
				errEl.style.display = '';
				return;
			}
			self.runQuickCtl(['host-limit', 'set', mac, String(up), String(dn)],
				_('Device limit applied:') + ratePair(up, dn), { kind: 'host', key: mac }, mac, errEl);
		};

		var footBtns = [
			E('button', {
				'type': 'button',
				'class': 'zsqm-qp-foot-btn',
				'click': function() { self.backToQuickPanel(mac); }
			}, _('Back'))
		];
		if (state.host) {
			footBtns.push(E('button', {
				'type': 'button',
				'class': 'zsqm-qp-foot-btn danger',
				'disabled': ro ? 'disabled' : null,
				'click': function() {
					if (ro) { self.deviceWarnReadOnly(errEl); return; }
					self.runQuickCtl(['host-limit', 'del', mac], _('Device limit removed for this client'), null, mac, errEl);
				}
			}, _('Remove Limit')));
		}
		footBtns.push(E('button', {
			'type': 'button',
			'class': 'zsqm-qp-foot-btn primary',
			'disabled': ro ? 'disabled' : null,
			'click': saveLimit
		}, _('Save & Apply')));

		ui.showModal(_('Device Limit'), [
			E('div', { 'class': 'zsqm-quick-body zsqm-qp-sheet' }, [
				E('div', { 'class': 'zsqm-qp-sheet-head' }, [
					E('button', { 'type': 'button', 'class': 'zsqm-qp-back', 'title': _('Back'), 'click': function() { self.backToQuickPanel(mac); } }, [ iconSvg('back', 19) ]),
					E('div', { 'class': 'zsqm-qp-sheet-title-wrap' }, [
						E('div', { 'class': 'zsqm-qp-sheet-title' }, _('Device Limit')),
						E('div', { 'class': 'zsqm-qp-sheet-sub' }, [ name + ' ' + _('· NPU hardware MAC token bucket') ])
					]),
					E('button', { 'type': 'button', 'class': 'zsqm-qp-close', 'title': _('Close'), 'click': ui.hideModal }, [ iconSvg('close', 17) ])
				]),
				E('div', { 'class': 'zsqm-qp-sheet-body' }, [
					ro ? E('div', { 'class': 'zsqm-qp-ro-note' }, _('This account is read-only; limits are view-only.')) : '',
					warnPolicy,
					E('div', { 'class': 'zsqm-qp-field-label' }, _('Common presets (uplink / downlink)')),
					presets,
					E('div', { 'class': 'zsqm-qp-form-grid' }, [
						E('label', { 'class': 'zsqm-qp-field' }, [
							E('span', {}, _('Uplink Limit')),
							E('div', { 'class': 'zsqm-qp-input-wrap' }, [ upIn, E('span', { 'class': 'zsqm-qp-unit' }, 'kbit/s') ])
						]),
						E('label', { 'class': 'zsqm-qp-field' }, [
							E('span', {}, _('Downlink Limit')),
							E('div', { 'class': 'zsqm-qp-input-wrap' }, [ downIn, E('span', { 'class': 'zsqm-qp-unit' }, 'kbit/s') ])
						])
					]),
					errEl,
					E('div', { 'class': 'zsqm-qp-tip' }, _('0 = unlimited in that direction; applied to the NPU hardware token bucket on save and persistent across reloads/reboots.'))
				]),
				E('div', { 'class': 'zsqm-qp-foot button-row' }, footBtns)
			])
		], 'cbi-modal', 'zsqm-modal', 'zsqm-quick-modal');
	},

	openQuickScheduleSheet: function(c) {
		var self = this;
		self._quickModalSeq = (self._quickModalSeq || 0) + 1;
		var mac = String(c.mac || '').toLowerCase();
		var name = c.hostname || c.ip || c.mac;
		var state = self.getDeviceQuickState(mac);
		var existing = state.schedules.length ? state.schedules[0] : null;
		var ro = self.isReadOnly();

		ui.hideModal();

		var initDays = existing ? Object.assign({}, existing.days) : {
			'1': true, '2': true, '3': true, '4': true, '5': true, '6': true, '0': true
		};
		var initStart = existing ? (existing.start === '24:00' ? '00:00' : existing.start) : '23:00';
		var initEnd = existing ? ((existing.end === '24:00' || existing.end === '00:00') ? '23:59' : existing.end) : '07:00';

		var dayInputs = {};
		var dayRow = E('div', { 'class': 'zsqm-qp-days' }, WEEKDAYS.map(function(w) {
			var cb = E('input', {
				'type': 'checkbox',
				'checked': initDays[w.val] ? 'checked' : null,
				'disabled': ro ? 'disabled' : null
			});
			dayInputs[w.val] = cb;
			return E('label', { 'class': 'zsqm-qp-day' }, [ cb, E('span', {}, w.label) ]);
		}));
		var applyPreset = function(kind) {
			if (ro)
				return;
			ALL_DAYS.forEach(function(d) {
				if (kind === 'all')
					dayInputs[d].checked = true;
				else if (kind === 'workdays')
					dayInputs[d].checked = [ '1', '2', '3', '4', '5' ].indexOf(d) >= 0;
				else if (kind === 'weekend')
					dayInputs[d].checked = [ '0', '6' ].indexOf(d) >= 0;
			});
		};
		var dayPresets = E('div', { 'class': 'zsqm-qp-day-presets' }, [
			E('button', { 'type': 'button', 'class': 'zsqm-qp-mini', 'disabled': ro ? 'disabled' : null, 'click': function() { applyPreset('all'); } }, _('Daily')),
			E('button', { 'type': 'button', 'class': 'zsqm-qp-mini', 'disabled': ro ? 'disabled' : null, 'click': function() { applyPreset('workdays'); } }, _('Weekdays')),
			E('button', { 'type': 'button', 'class': 'zsqm-qp-mini', 'disabled': ro ? 'disabled' : null, 'click': function() { applyPreset('weekend'); } }, _('Weekends'))
		]);

		var startIn = E('input', {
			'class': 'zsqm-qp-input',
			'type': 'time',
			'value': initStart,
			'disabled': ro ? 'disabled' : null
		});
		var endIn = E('input', {
			'class': 'zsqm-qp-input',
			'type': 'time',
			'value': initEnd,
			'disabled': ro ? 'disabled' : null
		});
		var errEl = E('div', { 'class': 'zsqm-qp-error', 'style': 'display:none;' });

		var multiNote = state.schedules.length > 1
			? E('div', { 'class': 'zsqm-qp-note' }, [ E('div', { 'class': 'zsqm-qp-note-text' }, [
				_('detected') + ' ' + state.schedules.length + ' ' + _('whole-device scheduled disconnect rules; this edits the most recent one, and clearing removes all of them.')
			]) ])
			: '';

		var saveSchedule = function() {
			errEl.style.display = 'none';
			if (ro) {
				self.deviceWarnReadOnly(errEl);
				return;
			}
			var picked = [];
			WEEKDAYS.forEach(function(w) {
				if (dayInputs[w.val].checked)
					picked.push(w.val);
			});
			if (!picked.length) {
				errEl.textContent = _('Select at least one active day.');
				errEl.style.display = '';
				return;
			}
			var stVal = String(startIn.value || '').trim();
			var enVal = String(endIn.value || '').trim();
			if (!/^\d{2}:\d{2}$/.test(stVal) || !/^\d{2}:\d{2}$/.test(enVal)) {
				errEl.textContent = _('Enter valid start and end times.');
				errEl.style.display = '';
				return;
			}
			if (stVal === enVal) {
				errEl.textContent = _('Start and end times cannot be equal; use One-Click Block for all-day blocking.');
				errEl.style.display = '';
				return;
			}
			var wVal = picked.length === 7 ? 'all' : picked.join(',');
			var targetQueue = (existing && existing.raw && existing.raw.target_queue != null) ? String(existing.raw.target_queue) : '1';
			self.runQuickPolicy(function() {
				var sid = existing ? existing.sid : uci.add('sqm-npu', 'mac_policy');
				uci.set('sqm-npu', sid, 'name', (existing && existing.name) ? existing.name : name);
				uci.set('sqm-npu', sid, 'mac', mac);
				uci.set('sqm-npu', sid, 'enabled', '1');
				uci.set('sqm-npu', sid, 'mode', 'block');
				uci.set('sqm-npu', sid, 'target_queue', targetQueue);
				uci.set('sqm-npu', sid, 'weekdays', wVal);
				uci.set('sqm-npu', sid, 'start_time', stVal);
				uci.set('sqm-npu', sid, 'end_time', enVal);
				uci.set('sqm-npu', sid, 'quic_fallback', '0');
				uci.set('sqm-npu', sid, 'block_doh', '0');
				[ 'cats', 'apps', 'quota_min', 'quota_mb' ].forEach(function(k) {
					uci.unset('sqm-npu', sid, k);
				});
			}, existing ? _('Scheduled block updated:') + daysText((function() { var s = {}; picked.forEach(function(d) { s[d] = true; }); return s; })()) + ' ' + stVal + '–' + enVal
				: _('Scheduled block set:') + daysText((function() { var s = {}; picked.forEach(function(d) { s[d] = true; }); return s; })()) + ' ' + stVal + '–' + enVal, mac, errEl);
		};

		var footBtns = [
			E('button', {
				'type': 'button',
				'class': 'zsqm-qp-foot-btn',
				'click': function() { self.backToQuickPanel(mac); }
			}, _('Back'))
		];
		if (existing) {
			footBtns.push(E('button', {
				'type': 'button',
				'class': 'zsqm-qp-foot-btn danger',
				'disabled': ro ? 'disabled' : null,
				'click': function() {
					if (ro) { self.deviceWarnReadOnly(errEl); return; }
					self.runQuickPolicy(function() {
						state.schedules.forEach(function(sec) {
							uci.remove('sqm-npu', sec.sid);
						});
					}, _('Scheduled block cleared'), mac, errEl);
				}
			}, _('Clear Schedule')));
		}
		footBtns.push(E('button', {
			'type': 'button',
			'class': 'zsqm-qp-foot-btn primary',
			'disabled': ro ? 'disabled' : null,
			'click': saveSchedule
		}, existing ? _('Save Changes') : _('Enable Scheduled Block')));

		ui.showModal(_('Scheduled block'), [
			E('div', { 'class': 'zsqm-quick-body zsqm-qp-sheet' }, [
				E('div', { 'class': 'zsqm-qp-sheet-head' }, [
					E('button', { 'type': 'button', 'class': 'zsqm-qp-back', 'title': _('Back'), 'click': function() { self.backToQuickPanel(mac); } }, [ iconSvg('back', 19) ]),
					E('div', { 'class': 'zsqm-qp-sheet-title-wrap' }, [
						E('div', { 'class': 'zsqm-qp-sheet-title' }, _('Scheduled block')),
						E('div', { 'class': 'zsqm-qp-sheet-sub' }, [ name + ' ' + _('· blocks the whole device on a weekly schedule') ])
					]),
					E('button', { 'type': 'button', 'class': 'zsqm-qp-close', 'title': _('Close'), 'click': ui.hideModal }, [ iconSvg('close', 17) ])
				]),
				E('div', { 'class': 'zsqm-qp-sheet-body' }, [
					ro ? E('div', { 'class': 'zsqm-qp-ro-note' }, _('This account is read-only; scheduled block settings are view-only.')) : '',
					multiNote,
					E('div', { 'class': 'zsqm-qp-field-label' }, _('Active Days')),
					dayPresets,
					dayRow,
					E('div', { 'class': 'zsqm-qp-field-label' }, _('Active Hours (overnight supported, e.g. 23:00 to 07:00)')),
					E('div', { 'class': 'zsqm-qp-time-row' }, [
						E('label', { 'class': 'zsqm-qp-field' }, [ E('span', {}, _('Start Time')), startIn ]),
						E('span', { 'class': 'zsqm-qp-time-sep' }, _('to')),
						E('label', { 'class': 'zsqm-qp-field' }, [ E('span', {}, _('End Time')), endIn ])
					]),
					errEl,
					E('div', { 'class': 'zsqm-qp-tip' }, _('Repeats weekly after saving: blocks the device during the window and restores it afterwards. Use One-Click Block for all-day blocking.'))
				]),
				E('div', { 'class': 'zsqm-qp-foot button-row' }, footBtns)
			])
		], 'cbi-modal', 'zsqm-modal', 'zsqm-quick-modal');
	}
};

return baseclass.extend({
	methods: methods
});
