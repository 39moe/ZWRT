'use strict';
'require baseclass';
'require dom';
'require zte-audit-v2.format as fmt';
'require zte-audit-v2.ui as aui';
'require zte-audit-v2.icons-v2 as icons';

/* Every DOM child goes through the XSS-safe wrapper (text nodes, no innerHTML). */
var E = aui.el;

/*
 * Tab 3 - Device profiles.
 *
 * Data source: ubus zte.audit.devices.  W15 enriches the daemon aggregation
 * with a read-only view of the SQM statistics source (mac-snap), therefore
 * hardware rx/tx counters, per-app bytes/queue and per-device app lists stay
 * available even when SQM QoS itself is disabled.  When that source is not
 * available the panel degrades to audit-only data ("statistics unavailable"),
 * never to an error page.
 */

var TOP_APPS = 8;
var TOP_DOMAINS = 10;

function selectedDevice(view) {
	var S = view.uiState.profiles;
	var list = view.model.devices || [];
	var mac = S.selectedMac;
	var found = null;
	list.forEach(function(dev) {
		if (!found && (dev.mac === mac || dev.ip === mac))
			found = dev;
	});
	if (!found && list.length)
		found = list[0];
	return found;
}

function statsUnavailable(dev) {
	if (!dev)
		return true;
	if (dev.stats_available === false)
		return true;
	return !(dev.rx_bytes || dev.tx_bytes || dev.rx_pkts || dev.tx_pkts ||
		(dev.apps || []).length);
}

function devMatches(dev, needle) {
	if (!needle)
		return true;
	var q = String(needle).trim().toLowerCase();
	if (!q)
		return true;
	return [ dev.label, dev.hostname, dev.alias, dev.ip, dev.mac ]
		.some(function(v) { return v && String(v).toLowerCase().indexOf(q) >= 0; });
}

function renderToolbar(view) {
	var S = view.uiState.profiles;
	var input = aui.input({
		value: S.search,
		placeholder: fmt.T('zte-audit.devices.search_ph'),
		onInput: function(ev) { view.profilesSearch(ev && ev.target ? ev.target.value : ''); }
	});
	return E('div', { 'class': 'zaudit-profiles-toolbar' }, [
		E('div', { 'class': 'zaudit-filter-search' }, [ input ]),
		E('span', { 'class': 'zaudit-toolbar-note' },
			fmt.tf('zte-audit.devices.count', fmt.fmtInt((view.model.devices || []).length))),
		aui.button(fmt.T('zte-audit.common.refresh'), {
			small: true,
			click: function() { view.manualRefresh(); }
		})
	]);
}

function renderListItem(view, dev, selected) {
	var chips = [
		E('span', { 'class': 'zaudit-chip' },
			fmt.tf('zte-audit.devices.audit_count_val', fmt.fmtInt(dev.count))),
		E('span', { 'class': 'zaudit-chip' },
			fmt.tf('zte-audit.devices.rx_tx_short', fmt.fmtBytes(dev.rx_bytes), fmt.fmtBytes(dev.tx_bytes)))
	];
	if (dev.ageSec !== null && dev.ageSec !== undefined)
		chips.push(E('span', { 'class': 'zaudit-chip is-muted' },
			fmt.T('zte-audit.devices.active') + ' ' + fmt.fmtAge(dev.ageSec)));

	var name = dev.label || fmt.T('zte-audit.devices.unknown');
	var sub = [ dev.ip || '—', dev.mac || '—' ].join(' · ');

	return E('div', {
		'class': 'zaudit-dev-item' + (selected ? ' is-selected' : ''),
		'role': 'button',
		'tabindex': '0',
		'click': function() { view.profilesSelect(dev.mac || dev.ip); },
		'keydown': function(ev) {
			if (ev && (ev.key === 'Enter' || ev.key === ' ')) {
				ev.preventDefault();
				view.profilesSelect(dev.mac || dev.ip);
			}
		}
	}, [
		E('div', { 'class': 'zaudit-dev-main' }, [
			E('div', { 'class': 'zaudit-dev-name' }, [ name ]),
			E('div', { 'class': 'zaudit-dev-sub' }, [ sub ])
		]),
		E('div', { 'class': 'zaudit-dev-chips' }, chips)
	]);
}

function renderList(view) {
	var S = view.uiState.profiles;
	var devices = (view.model.devices || []).filter(function(dev) { return devMatches(dev, S.search); });

	if (!devices.length) {
		if (view.devicesError)
			return aui.state('info', fmt.T('zte-audit.devices.stats_unavailable'),
				fmt.T('zte-audit.devices.stats_unavailable_hint'), [
					aui.button(fmt.T('zte-audit.common.retry'), { click: function() { view.manualRefresh(); } })
				]);
		return aui.state('empty',
			S.search ? fmt.T('zte-audit.devices.no_match') : fmt.T('zte-audit.devices.empty'),
			S.search ? fmt.T('zte-audit.devices.no_match_hint') : fmt.T('zte-audit.devices.empty_hint'),
			null);
	}

	var selected = selectedDevice(view);
	var selectedKey = selected ? (selected.mac || selected.ip) : null;
	var items = devices.map(function(dev) {
		return renderListItem(view, dev, selectedKey && (dev.mac === selectedKey || dev.ip === selectedKey));
	});
	return E('div', { 'class': 'zaudit-dev-list' }, items);
}

function renderAppTable(dev) {
	var apps = (dev.apps || []).slice(0, TOP_APPS);
	if (!apps.length)
		return E('div', { 'class': 'zaudit-muted zaudit-dev-empty-line' },
			fmt.T('zte-audit.devices.stats_unavailable'));

	var rows = apps.map(function(app) {
		var cat = [];
		if (app.cat)
			cat.push(aui.tag('neutral', app.cat));
		if (app.queue !== '' && app.queue !== null && app.queue !== undefined)
			cat.push(aui.tag('info', fmt.tf('zte-audit.devices.queue_n', app.queue)));
		return E('tr', {}, [
			E('td', {}, [
				E('div', { 'class': 'zaudit-dev-app-name' }, [ icons.el(app.appId), app.name ]),
				cat.length ? E('div', { 'class': 'zaudit-dev-app-meta' }, cat) : null
			]),
			E('td', { 'class': 'zaudit-num' }, fmt.fmtInt(app.hits)),
			E('td', { 'class': 'zaudit-num' }, fmt.fmtBytes(app.bytes))
		]);
	});

	return E('div', { 'class': 'zaudit-table-wrap zaudit-dev-table-wrap' }, [
		E('table', { 'class': 'zaudit-table zaudit-dev-table' }, [
			E('thead', {}, [
				E('tr', {}, [
					E('th', {}, fmt.T('zte-audit.devices.top_apps')),
					E('th', { 'class': 'zaudit-num' }, fmt.T('zte-audit.devices.hits')),
					E('th', { 'class': 'zaudit-num' }, fmt.T('zte-audit.devices.bytes'))
				])
			]),
			E('tbody', {}, rows)
		])
	]);
}

function renderDomainList(view, dev) {
	var domains = (dev.domains || []).slice(0, TOP_DOMAINS);
	if (!domains.length)
		return E('div', { 'class': 'zaudit-muted zaudit-dev-empty-line' },
			fmt.T('zte-audit.devices.top_domains_empty'));

	return E('div', { 'class': 'zaudit-dev-domain-list' }, domains.map(function(domain) {
		return E('button', {
			'type': 'button',
			'class': 'zaudit-dev-domain',
			'title': fmt.T('zte-audit.devices.view_logs'),
			'click': function() { view.jumpToLogs({ q: domain.name }); }
		}, [
			E('span', { 'class': 'zaudit-dev-domain-name' }, domain.name),
			E('span', { 'class': 'zaudit-num zaudit-muted' }, fmt.fmtInt(domain.count))
		]);
	}));
}

function renderDetail(view) {
	var dev = selectedDevice(view);
	if (!dev) {
		if (view.devicesError)
			return aui.state('info', fmt.T('zte-audit.devices.stats_unavailable'),
				fmt.T('zte-audit.devices.stats_unavailable_hint'), null);
		return aui.card([
			aui.state('empty', fmt.T('zte-audit.devices.select_hint'), null, null)
		]);
	}

	var unavailable = statsUnavailable(dev);
	var header = E('div', { 'class': 'zaudit-detail-hd' }, [
		E('div', {}, [
			E('div', { 'class': 'zaudit-detail-title' }, [ dev.label || fmt.T('zte-audit.devices.unknown') ]),
			E('div', { 'class': 'zaudit-detail-sub' },
				[ dev.ip || '—', dev.mac || '—' ].join(' · ')),
			dev.alias && dev.hostname
				? E('div', { 'class': 'zaudit-detail-sub' }, dev.hostname)
				: null
		]),
		E('div', { 'class': 'zaudit-btn-row' }, [
			aui.button(fmt.T('zte-audit.devices.view_logs'), {
				small: true,
				click: function() { view.jumpToLogs({ mac: dev.mac }); }
			}),
			aui.button(fmt.T('zte-audit.devices.rename'), {
				small: true,
				click: function() { view.profilesRename(dev); }
			})
		])
	]);

	var kpis = E('div', { 'class': 'zaudit-dev-kpis' }, [
		aui.kpi(fmt.T('zte-audit.devices.audit_count'),
			fmt.fmtInt(dev.count),
			fmt.T('zte-audit.devices.audit_count_foot')),
		aui.kpi(fmt.T('zte-audit.devices.last_seen'),
			dev.ageSec !== null && dev.ageSec !== undefined ? fmt.fmtAge(dev.ageSec) : '—',
			fmt.T('zte-audit.devices.last_seen_foot')),
		aui.kpi(fmt.T('zte-audit.devices.rx_bytes'),
			unavailable ? '—' : fmt.fmtBytes(dev.rx_bytes),
			unavailable ? fmt.T('zte-audit.devices.hw_pending') : fmt.T('zte-audit.devices.hw_rx_foot')),
		aui.kpi(fmt.T('zte-audit.devices.tx_bytes'),
			unavailable ? '—' : fmt.fmtBytes(dev.tx_bytes),
			unavailable ? fmt.T('zte-audit.devices.hw_pending') : fmt.T('zte-audit.devices.hw_tx_foot'))
	]);

	if (!unavailable && (dev.rx_pkts || dev.tx_pkts)) {
		kpis.appendChild(E('div', { 'class': 'zaudit-dev-pkts zaudit-muted' }, 
			fmt.tf('zte-audit.devices.rx_tx_pkts', fmt.fmtInt(dev.rx_pkts), fmt.fmtInt(dev.tx_pkts))));
	}

	var body = [ header, kpis ];
	if (unavailable)
		body.push(aui.callout('info', fmt.T('zte-audit.devices.stats_unavailable'),
			fmt.T('zte-audit.devices.stats_unavailable_hint'), null));

	body.push(aui.sectionHeader(fmt.T('zte-audit.devices.top_apps'),
		fmt.T('zte-audit.devices.top_apps_hint')));
	body.push(renderAppTable(dev));

	body.push(aui.sectionHeader(fmt.T('zte-audit.devices.top_domains'),
		fmt.T('zte-audit.devices.top_domains_hint')));
	body.push(renderDomainList(view, dev));

	body.push(E('div', { 'class': 'zaudit-muted zaudit-dev-footnote' },
		fmt.T('zte-audit.devices.footnote')));

	return aui.card(body, 'zaudit-dev-detail-card');
}

function renderBody(view) {
	var refs = view.profilesRefs;
	if (!refs)
		return;
	dom.content(refs.listHost, renderList(view));
	dom.content(refs.detailHost, renderDetail(view));
}

function render(view) {
	var root = E('div', { 'class': 'zaudit-panel zaudit-panel-profiles' }, [
		renderToolbar(view),
		E('div', { 'class': 'zaudit-dev-layout' }, [
			E('div', { 'class': 'zaudit-dev-col' }, [
				E('div', { 'class': 'zaudit-dev-list-host' }, renderList(view))
			]),
			E('div', { 'class': 'zaudit-dev-col zaudit-dev-detail' }, [
				E('div', { 'class': 'zaudit-dev-detail-host' }, renderDetail(view))
			])
		])
	]);

	view.profilesRefs = {
		root: root,
		listHost: root.querySelector('.zaudit-dev-list-host'),
		detailHost: root.querySelector('.zaudit-dev-detail-host')
	};
	return root;
}

return baseclass.extend({
	render: render,
	renderBody: renderBody
});
