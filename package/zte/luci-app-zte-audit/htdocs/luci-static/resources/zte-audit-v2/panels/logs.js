'use strict';
'require baseclass';
'require dom';
'require zte-audit-v2.format as fmt';
'require zte-audit-v2.ui as aui';
'require zte-audit-v2.icons-v2 as icons';
'require zte-audit-v2.api as api';

/* Every DOM child goes through the XSS-safe wrapper (text nodes, no innerHTML). */
var E = aui.el;

/*
 * Tab 2 - Audit Log.
 *
 * All filtering and paging happens on server side (offset/limit, limit <= 200).
 * Only one page is materialized in the DOM; pages larger than 80 rows are
 * additionally windowed with a fixed-row-height virtual scroller so a 200-row
 * page never creates 200 live table rows on the A53. CSV export is generated
 * by the daemon (a "current page" fallback builds a local CSV from the page
 * already in memory).
 */

var COLUMNS = [
	{ id: 'time', label: 'zte-audit.logs.col.time', width: '96px' },
	{ id: 'endpoint', label: 'zte-audit.logs.col.endpoint', width: '196px' },
	{ id: 'app', label: 'zte-audit.logs.col.app', width: '176px' },
	{ id: 'domain', label: 'zte-audit.logs.col.domain', width: 'auto' },
	{ id: 'remote', label: 'zte-audit.logs.col.remote', width: '188px' },
	{ id: 'engine', label: 'zte-audit.logs.col.engine', width: '142px' },
	{ id: 'flags', label: 'zte-audit.logs.col.flags', width: '128px' }
];

var VIRTUAL_ROW_HEIGHT = 46;
var VIRTUAL_VIEW_HEIGHT = 546;
var VIRTUAL_OVERSCAN = 6;
var VIRTUAL_THRESHOLD = 80;

function isMobile() {
	try {
		return !!(typeof window !== 'undefined' && window.matchMedia &&
			window.matchMedia('(max-width: 720px)').matches);
	} catch (e) {
		return false;
	}
}

function filtersActive(filters) {
	return !!(filters && (filters.q || (filters.mac && filters.mac !== 'all') ||
		(filters.engine && filters.engine !== 'all') || (filters.range && filters.range !== 'all')));
}

function colgroup() {
	var cols = COLUMNS.map(function(col) {
		return E('col', { 'style': col.width === 'auto' ? '' : ('width:' + col.width + ';') });
	});
	return E('colgroup', {}, cols);
}

function headRow() {
	return E('tr', {}, COLUMNS.map(function(col) {
		return E('th', { 'scope': 'col' }, fmt.T(col.label));
	}));
}

function td(label, children, extraClass) {
	var attrs = { 'data-label': label };
	if (extraClass)
		attrs['class'] = extraClass;
	return E('td', attrs, children);
}

function domainCell(rec) {
	var info = fmt.engineInfo(rec.engineId);
	var quicNoDomain = !rec.domain && (info.id === 'quic' || info.id === 'quic_meta');
	var text = rec.domain || (quicNoDomain
		? fmt.T('zte-audit.logs.quic_metadata_fallback')
		: fmt.T('zte-audit.common.none'));
	var attrs = { 'class': 'zaudit-domain' + (rec.domain ? '' : ' is-hidden-domain') };
	if (rec.domain)
		attrs.title = rec.domain;
	else
		attrs.title = quicNoDomain
			? fmt.T('zte-audit.logs.quic_metadata_tip')
			: fmt.T('zte-audit.engine.hidden_tip');
	return E('div', attrs, [
		E('span', { 'class': 'zaudit-domain-name' }, text),
		E('span', { 'class': 'zaudit-domain-src' }, info.label)
	]);
}

function flagsCell(rec) {
	var items = [];
	if (rec.flags.hw)
		items.push(aui.tag('ok', fmt.T('zte-audit.flag.hw')));
	if (rec.flags.ipv6)
		items.push(aui.tag('info', fmt.T('zte-audit.flag.ipv6')));
	if (rec.flags.dnsDedupe)
		items.push(aui.tag('neutral', fmt.T('zte-audit.flag.dns_dedupe')));
	if (rec.truncated)
		items.push(aui.tag('warn', fmt.T('zte-audit.flag.truncated'), fmt.T('zte-audit.engine.hidden_tip')));
	if (rec.actionId !== 'forward') {
		var action = fmt.actionInfo(rec.actionId);
		items.push(aui.tag(action.tone, action.label));
	}
	if (!items.length)
		return E('span', { 'class': 'zaudit-muted' }, fmt.T('zte-audit.common.none'));
	return E('div', { 'class': 'zaudit-flag-list' }, items);
}

function endpointCell(view, rec) {
	var dev = (view.deviceMap && rec.mac) ? view.deviceMap[rec.mac] : null;
	var head = rec.alias || (dev ? dev.label : '') ||
		rec.hostname || rec.ip || rec.mac || fmt.T('zte-audit.common.unknown');
	var title = rec.alias || (dev ? (dev.alias || dev.hostname || dev.ip || dev.mac) : '') ||
		rec.hostname || rec.ip || rec.mac || '';
	var sub = [ rec.ip, rec.mac ].filter(function(v) { return !!v; }).join(' · ');
	return E('div', { 'class': 'zaudit-endpoint', 'title': title }, [
		E('div', { 'class': 'zaudit-endpoint-name' }, head),
		E('div', { 'class': 'zaudit-endpoint-sub' }, sub || fmt.T('zte-audit.common.none'))
	]);
}

function appCell(rec) {
	var app = rec.appName || fmt.T('zte-audit.logs.app_unclassified');
	var group = rec.groupName || (rec.groupId > 0 ? ('Group #' + rec.groupId) : fmt.T('zte-audit.logs.group_unknown'));
	return E('div', { 'class': 'zaudit-app' }, [
		icons.el(rec.appId),
		E('div', { 'class': 'zaudit-app-text' }, [
			E('div', { 'class': 'zaudit-app-name' }, app),
			E('div', { 'class': 'zaudit-app-group' }, group)
		])
	]);
}

function remoteCell(rec) {
	var proto = rec.proto ? rec.proto.toUpperCase() : '';
	var isIpv6 = (rec.family === 'ipv6') || !!(rec.flags && rec.flags.ipv6);
	var remoteText = rec.remote || fmt.T('zte-audit.common.none');
	var title = rec.remote
		? rec.remote
		: (isIpv6 ? fmt.T('zte-audit.logs.remote_ipv6_unavailable') : fmt.T('zte-audit.logs.remote_unknown'));
	var sub = [ proto, isIpv6 ? 'IPv6' : '' ].filter(function(v) { return !!v; }).join(' · ');
	return E('div', { 'class': 'zaudit-remote' }, [
		E('div', { 'class': 'zaudit-mono' + (rec.remote ? '' : ' zaudit-muted'), 'title': title }, remoteText),
		sub ? E('div', { 'class': 'zaudit-remote-proto' }, sub) : null
	]);
}

function buildRow(view, rec, index) {
	return E('tr', { 'class': 'zaudit-row', 'data-seq': rec.seq || String(index) }, [
		td(fmt.T('zte-audit.logs.col.time'),
			E('div', { 'class': 'zaudit-time', 'title': rec.timeTitle || '' }, [
				E('span', { 'class': 'zaudit-num' }, rec.timeText),
				(rec.ageSec != null) ? E('span', { 'class': 'zaudit-time-age' }, fmt.fmtAge(rec.ageSec)) : null
			])),
		td(fmt.T('zte-audit.logs.col.endpoint'), endpointCell(view, rec)),
		td(fmt.T('zte-audit.logs.col.app'), appCell(rec)),
		td(fmt.T('zte-audit.logs.col.domain'), domainCell(rec), 'zaudit-col-domain'),
		td(fmt.T('zte-audit.logs.col.remote'), remoteCell(rec)),
		td(fmt.T('zte-audit.logs.col.engine'),
			(function() {
				var info = fmt.engineInfo(rec.engineId);
				return aui.tag(info.tone, info.label, info.tip);
			})()),
		td(fmt.T('zte-audit.logs.col.flags'), flagsCell(rec))
	]);
}

function spacerRow(height) {
	return E('tr', { 'class': 'zaudit-row-spacer' }, [
		E('td', {
			'colspan': String(COLUMNS.length),
			'style': 'height:' + height + 'px;padding:0;border:0;'
		}, '')
	]);
}

function buildPlainTable(view, records) {
	var table = E('table', { 'class': 'zaudit-table' }, [
		colgroup(),
		E('thead', {}, headRow()),
		E('tbody', {}, records.map(function(rec, idx) { return buildRow(view, rec, idx); }))
	]);
	return E('div', { 'class': 'zaudit-table-wrap' }, table);
}

function buildVirtualTable(view, records) {
	var scrollTopSaved = Number(view.uiState.logs.scrollTop) || 0;
	var wrap = E('div', {
		'class': 'zaudit-table-scroll',
		'style': 'max-height:' + VIRTUAL_VIEW_HEIGHT + 'px;'
	});
	var tbody = E('tbody');
	var table = E('table', { 'class': 'zaudit-table is-virtual' }, [
		colgroup(),
		E('thead', {}, headRow()),
		tbody
	]);
	wrap.appendChild(table);

	var win = { start: -1, end: -1 };

	function paint() {
		var total = records.length;
		var scrollTop = Number(wrap.scrollTop) || 0;
		var first = Math.floor(scrollTop / VIRTUAL_ROW_HEIGHT);
		var visible = Math.ceil(VIRTUAL_VIEW_HEIGHT / VIRTUAL_ROW_HEIGHT) + VIRTUAL_OVERSCAN * 2;
		var start = Math.max(0, first - VIRTUAL_OVERSCAN);
		var end = Math.min(total, start + visible);
		if (start === win.start && end === win.end)
			return;
		win.start = start;
		win.end = end;
		var children = [];
		if (start > 0)
			children.push(spacerRow(start * VIRTUAL_ROW_HEIGHT));
		for (var i = start; i < end; i++)
			children.push(buildRow(view, records[i], i));
		if (end < total)
			children.push(spacerRow((total - end) * VIRTUAL_ROW_HEIGHT));
		dom.content(tbody, children);
	}

	wrap.addEventListener('scroll', function() {
		view.uiState.logs.scrollTop = wrap.scrollTop;
		paint();
	});

	if (scrollTopSaved > 0)
		wrap.scrollTop = scrollTopSaved;
	paint();
	return wrap;
}

function buildTable(view) {
	var L = view.uiState.logs;

	if (L.error && !L.records.length) {
		return aui.errorBox(fmt.T('zte-audit.logs.failed'), L.error, function() {
			view.logsReload();
		});
	}
	if (L.loading && !L.records.length)
		return aui.loading(fmt.T('zte-audit.logs.loading'));
	if (!L.records.length) {
		var filtered = filtersActive(L.filters);
		return aui.state('empty',
			filtered ? fmt.T('zte-audit.logs.empty') : fmt.T('zte-audit.logs.empty_all'),
			filtered ? fmt.T('zte-audit.logs.empty_hint') : fmt.T('zte-audit.logs.empty_all_hint'),
			filtered ? [ aui.button(fmt.T('zte-audit.logs.reset_filters'), {
				click: function() { view.logsResetFilters(); }
			}) ] : null);
	}

	if (!isMobile() && L.records.length > VIRTUAL_THRESHOLD)
		return buildVirtualTable(view, L.records);
	return buildPlainTable(view, L.records);
}

function buildFilterBar(view) {
	var L = view.uiState.logs;
	var f = L.filters;

	var search = aui.input({
		type: 'search',
		value: f.q,
		placeholder: fmt.T('zte-audit.logs.search_ph'),
		ariaLabel: fmt.T('zte-audit.logs.search_ph'),
		onInput: function(ev) {
			view.logsQueueSearch(ev && ev.target ? ev.target.value : '');
		},
		onFocus: function() { L.focus = true; },
		onBlur: function() { L.focus = false; }
	});

	var deviceOptions = [ { value: 'all', label: fmt.T('zte-audit.logs.all_devices'), selected: !f.mac || f.mac === 'all' } ];
	(view.model.devices || []).forEach(function(dev) {
		var label = (dev.label || dev.hostname || dev.ip || dev.mac) +
			(dev.ip ? ' · ' + dev.ip : '');
		deviceOptions.push({
			value: dev.mac || dev.ip,
			label: label,
			selected: f.mac === (dev.mac || dev.ip)
		});
	});

	var engineOptions = [ { value: 'all', label: fmt.T('zte-audit.logs.all_engines'), selected: !f.engine || f.engine === 'all' } ];
	fmt.ENGINE_META.forEach(function(meta) {
		if (meta.id === 'none')
			return;
		engineOptions.push({
			value: meta.id,
			label: fmt.T(meta.label),
			selected: f.engine === meta.id
		});
	});

	var rangeOptions = api.RANGE_OPTIONS.map(function(opt) {
		return { value: opt.id, label: fmt.T(opt.label), selected: (f.range || 'all') === opt.id };
	});

	return E('div', { 'class': 'zaudit-filters' }, [
		E('div', { 'class': 'zaudit-filter-row' }, [
			E('div', { 'class': 'zaudit-filter-search' }, search),
			aui.select({
				options: deviceOptions,
				ariaLabel: fmt.T('zte-audit.devices.filter'),
				onChange: function(ev) { view.logsSetFilter('mac', ev.target.value); }
			}),
			aui.select({
				options: engineOptions,
				ariaLabel: fmt.T('zte-audit.logs.col.engine'),
				onChange: function(ev) { view.logsSetFilter('engine', ev.target.value); }
			}),
			aui.select({
				options: rangeOptions,
				ariaLabel: fmt.T('zte-audit.logs.all_ranges'),
				onChange: function(ev) { view.logsSetFilter('range', ev.target.value); }
			}),
			aui.button(fmt.T('zte-audit.logs.reset_filters'), {
				click: function() { view.logsResetFilters(); }
			})
		])
	]);
}

function buildHint(view) {
	var st = view.model.status;
	var L = view.uiState.logs;
	if (!st || !st.ring || L.headAtLoad == null)
		return null;
	var diff = Number(st.ring.head_seq) - Number(L.headAtLoad);
	if (!isFinite(diff) || diff <= 0)
		return null;
	return E('span', { 'class': 'zaudit-new-hint' }, [
		aui.pill('info', fmt.tf('zte-audit.logs.new_records', fmt.fmtInt(diff))),
		aui.button(fmt.T('zte-audit.logs.jump_newest'), {
			small: true,
			click: function() { view.logsGoPage(0); }
		})
	]);
}

function lastUpdateSeconds(view) {
	var st = view.model.status;
	var ns = st && Number(st.updated_ns);
	if (isFinite(ns) && ns > 0) {
		if (ns > 1e15)
			return Math.floor(ns / 1e9);
		if (ns > 1e12)
			return Math.floor(ns / 1e9);
		return Math.floor(ns);
	}
	if (view.model.loadedAt)
		return Math.floor(view.model.loadedAt / 1000);
	return null;
}

function buildActionBar(view, refs) {
	var L = view.uiState.logs;
	var mocked = !!(view.model.status && view.model.status.mock);
	var buttons = [
		aui.button(L.exporting ? fmt.T('zte-audit.logs.exporting') : fmt.T('zte-audit.logs.export'), {
			kind: 'primary',
			disabled: L.exporting,
			click: function() { view.logsExportCsv(); }
		}),
		aui.button(fmt.T('zte-audit.logs.export_page'), {
			disabled: L.exporting || !L.records.length,
			click: function() { view.logsExportPage(); }
		}),
		aui.button(fmt.T('zte-audit.logs.clear_buffer'), {
			kind: 'danger',
			disabled: mocked || !view.model.status,
			title: mocked ? fmt.T('zte-audit.status.service_down') : '',
			click: function() { view.logsClear(); }
		})
	];
	return E('div', { 'class': 'zaudit-actions' }, [
		refs.totalHost,
		refs.lastUpdateHost,
		refs.hintHost,
		E('span', { 'class': 'zaudit-actions-spacer' }),
		E('div', { 'class': 'zaudit-btn-row' }, buttons)
	]);
}

function buildPager(view) {
	var L = view.uiState.logs;
	var pages = Math.max(1, Math.ceil((Number(L.total) || 0) / L.limit));
	var page = Math.max(0, Math.min(L.page, pages - 1));
	var start = (Number(L.total) > 0 && L.records.length) ? (page * L.limit + 1) : 0;
	var end = (Number(L.total) > 0 && L.records.length) ? Math.min(page * L.limit + L.records.length, Number(L.total)) : 0;

	var sizeOptions = api.PAGE_SIZES.map(function(size) {
		return { value: String(size), label: String(size), selected: Number(L.limit) === size };
	});

	return E('div', { 'class': 'zaudit-pager' }, [
		E('span', { 'class': 'zaudit-pager-range zaudit-muted' },
			fmt.tf('zte-audit.logs.range_of', fmt.fmtInt(start), fmt.fmtInt(end), fmt.fmtInt(L.total))),
		E('span', { 'class': 'zaudit-pager-size' }, [
			E('span', { 'class': 'zaudit-muted' }, fmt.T('zte-audit.logs.rows_per_page')),
			aui.select({
				options: sizeOptions,
				onChange: function(ev) { view.logsSetLimit(ev.target.value); }
			})
		]),
		E('span', { 'class': 'zaudit-pager-info zaudit-num' },
			fmt.tf('zte-audit.logs.page', String(page + 1), String(pages))),
		E('div', { 'class': 'zaudit-btn-row' }, [
			aui.button(fmt.T('zte-audit.logs.prev'), {
				disabled: page <= 0,
				click: function() { view.logsGoPage(page - 1); }
			}),
			aui.button(fmt.T('zte-audit.logs.next'), {
				disabled: page >= pages - 1,
				click: function() { view.logsGoPage(page + 1); }
			})
		])
	]);
}

function renderBody(view) {
	var refs = view.logsRefs;
	if (!refs)
		return;
	var L = view.uiState.logs;

	dom.content(refs.tableHost, buildTable(view));
	dom.content(refs.pagerHost, buildPager(view));

	refs.totalHost.textContent = fmt.tf('zte-audit.logs.total', fmt.fmtInt(L.total));
	var updatedSec = lastUpdateSeconds(view);
	refs.lastUpdateHost.textContent = fmt.tf('zte-audit.logs.last_update',
		updatedSec === null ? '—' : fmt.fmtClock(updatedSec));

	var hint = buildHint(view);
	dom.content(refs.hintHost, hint ? [ hint ] : []);
}

function render(view) {
	var totalHost = E('span', { 'class': 'zaudit-total zaudit-num' }, '');
	var lastUpdateHost = E('span', { 'class': 'zaudit-last-update zaudit-muted' }, '');
	var hintHost = E('span', { 'class': 'zaudit-new-hint-host' }, '');
	var tableHost = E('div', { 'class': 'zaudit-table-host' }, '');
	var pagerHost = E('div', { 'class': 'zaudit-pager-host' }, '');

	var actions = buildActionBar(view, { totalHost: totalHost, lastUpdateHost: lastUpdateHost, hintHost: hintHost });
	var root = E('div', { 'class': 'zaudit-panel zaudit-panel-logs' }, [
		buildFilterBar(view),
		actions,
		tableHost,
		pagerHost
	]);

	view.logsRefs = {
		root: root,
		tableHost: tableHost,
		pagerHost: pagerHost,
		totalHost: totalHost,
		lastUpdateHost: lastUpdateHost,
		hintHost: hintHost
	};

	renderBody(view);
	return root;
}

/* Local CSV fallback for the current page only (server export is preferred). */
function buildCsv(records) {
	function cell(value) {
		var s = (value === null || value === undefined) ? '' : String(value);
		if (/^[=+\-@]/.test(s))
			s = "'" + s;
		if (/[",\r\n]/.test(s))
			s = '"' + s.replace(/"/g, '""') + '"';
		return s;
	}
	var header = [ 'Time', 'LAN IP', 'MAC', 'Hostname', 'Protocol', 'Remote',
		'Domain', 'Engine', 'Application', 'Group', 'Action', 'Bytes' ];
	var lines = [ header.map(cell).join(',') ];
	(records || []).forEach(function(rec) {
		var info = fmt.engineInfo(rec.engineId);
		lines.push([
			rec.timeTitle || rec.timeText,
			rec.ip,
			rec.mac,
			rec.hostname,
			rec.proto,
			rec.remote,
			rec.domain,
			info.label,
			rec.appName,
			rec.groupName,
			fmt.actionInfo(rec.actionId).label,
			rec.bytes
		].map(cell).join(','));
	});
	return '\ufeff' + lines.join('\r\n') + '\r\n';
}

return baseclass.extend({
	COLUMNS: COLUMNS,
	render: render,
	renderBody: renderBody,
	buildCsv: buildCsv,
	isMobile: isMobile,
	filtersActive: filtersActive
});
