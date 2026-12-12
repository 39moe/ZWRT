'use strict';
'require baseclass';
'require zte-audit-v2.format as fmt';
'require zte-audit-v2.ui as aui';
'require zte-audit-v2.icons-v2 as icons';

/* Every DOM child goes through the XSS-safe wrapper (text nodes, no innerHTML). */
var E = aui.el;

/*
 * Tab 1 - Overview (self-designed):
 *   engine / hardware-acceleration state card, audit KPI row (records,
 *   unique domains, dropped records), POL2 hardware traffic ranking
 *   (zte.audit.rank: top applications by bytes + per-queue aggregation,
 *   read-only SQM statistics source) and the audit-specific top domains /
 *   SNI list. No trend chart in P1 (kept for Phase 2 to avoid fake data).
 */

var ENGINE_PARSE_ROWS = [
	{ key: 'tls', engineId: 'tls' },
	{ key: 'http', engineId: 'http' },
	{ key: 'dns', engineId: 'dns' },
	{ key: 'quic_meta', engineId: 'quic_meta' },
	{ key: 'unknown', engineId: 'unknown' }
];

function aggregate(devices, key) {
	var map = {};
	var out = [];
	(devices || []).forEach(function(dev) {
		var items = dev[key] || [];
		items.forEach(function(item) {
			var name = item && item.name ? String(item.name) : '';
			if (!name)
				return;
			if (!map[name])
				map[name] = { name: name, count: 0 };
			map[name].count += Number(item.count) || 0;
		});
	});
	for (var k in map)
		if (map.hasOwnProperty(k))
			out.push(map[k]);
	out.sort(function(a, b) { return b.count - a.count; });
	return out;
}

function statusPill(st) {
	if (!st)
		return aui.pill('err', fmt.T('zte-audit.status.service_down'), fmt.T('zte-audit.mock.banner'));
	if (st.mock)
		return aui.pill('warn', fmt.T('zte-audit.status.mock'), fmt.T('zte-audit.mock.banner'));
	if (!st.running || !st.engine.enabled)
		return aui.pill('warn', fmt.T('zte-audit.status.stopped'), fmt.T('zte-audit.overview.engine_off'));
	return aui.pill('ok', fmt.T('zte-audit.status.running'));
}

function accelPill(st) {
	if (!st || !st.running)
		return aui.pill('neutral', fmt.T('zte-audit.status.hw_unknown'));
	if (st.engine.accel === 'hw')
		return aui.pill('ok', fmt.T('zte-audit.status.hw_on'), sourceText(st));
	if (st.engine.accel === 'sw')
		return aui.pill('warn', fmt.T('zte-audit.status.hw_off'), sourceText(st));
	return aui.pill('neutral', fmt.T('zte-audit.status.hw_unknown'));
}

function sourceText(st) {
	if (!st)
		return fmt.T('zte-audit.status.source_unknown');
	if (st.engine.source)
		return st.engine.source;
	if (st.engine.accel === 'hw')
		return fmt.T('zte-audit.status.source_hw');
	if (st.engine.accel === 'sw')
		return fmt.T('zte-audit.status.source_sw');
	return fmt.T('zte-audit.status.source_unknown');
}

function renderEngineCard(view) {
	var st = view.model.status;
	var ring = st.ring;
	var parse = st.engine.parse;
	var hasQuicSni = (parse.quic_sni !== null && parse.quic_sni !== undefined);
	var rows = ENGINE_PARSE_ROWS.slice();
	if (hasQuicSni)
		rows.push({ key: 'quic_sni', engineId: 'quic' });
	var totalParse = 0;
	rows.forEach(function(row) { totalParse += Number(parse[row.key]) || 0; });

	var segments = rows.map(function(row) {
		var value = Number(parse[row.key]) || 0;
		if (value <= 0 || totalParse <= 0)
			return null;
		var info = fmt.engineInfo(row.engineId);
		return E('div', {
			'class': 'zaudit-breakdown-seg is-' + info.tone,
			'style': 'width:' + (value * 100 / totalParse).toFixed(2) + '%;',
			'title': info.label + ': ' + fmt.fmtInt(value)
		});
	}).filter(function(n) { return n != null; });

	var legend = rows.map(function(row) {
		var value = Number(parse[row.key]) || 0;
		var info = fmt.engineInfo(row.engineId);
		return aui.tag(info.tone, info.label + ' · ' + fmt.fmtInt(value), info.tip);
	});

	var ringLabel = ring.size > 0
		? fmt.tf('zte-audit.overview.ring_usage', fmt.fmtInt(ring.used), fmt.fmtInt(ring.size), fmt.fmtPct(ring.used, ring.size))
		: fmt.T('zte-audit.common.none');

	var ringTone = ring.pct >= 90 ? 'warn' : 'ok';

	var droppedNode = ring.dropped > 0
		? aui.callout('warn', fmt.T('zte-audit.overview.dropped_warn'),
			fmt.tf('zte-audit.status.dropped', fmt.fmtInt(ring.dropped)), null)
		: null;

	var body = [
		aui.sectionHeader(fmt.T('zte-audit.overview.engine_card'), [
			aui.button(fmt.T('zte-audit.status.settings'), {
				click: function() { view.openSettings(); }
			})
		]),
		E('div', { 'class': 'zaudit-engine-grid' }, [
			E('div', { 'class': 'zaudit-engine-main' }, [
				E('div', { 'class': 'zaudit-pill-row' }, [
					statusPill(st),
					accelPill(st)
				]),
				E('div', { 'class': 'zaudit-engine-source' }, sourceText(st)),
				E('div', { 'class': 'zaudit-breakdown' }, segments.length ? segments : [
					E('div', { 'class': 'zaudit-breakdown-seg is-neutral', 'style': 'width:100%;' })
				]),
				E('div', { 'class': 'zaudit-chips' }, legend)
			]),
			E('div', { 'class': 'zaudit-engine-side' }, [
				aui.progress(ring.pct, ringTone, ringLabel),
				E('div', { 'class': 'zaudit-kv-list' }, [
					aui.kv(fmt.T('zte-audit.overview.sampled'), fmt.fmtInt(ring.sampled)),
					aui.kv(fmt.T('zte-audit.overview.in_ring'), fmt.fmtInt(ring.used) + ' / ' + fmt.fmtInt(ring.size)),
					aui.kv(fmt.T('zte-audit.overview.kpi.dropped'), fmt.fmtInt(ring.dropped))
				]),
				E('div', { 'class': 'zaudit-hint' }, fmt.T('zte-audit.overview.ring_hint'))
			])
		])
	];

	if (!st.engine.enabled) {
		body.push(aui.callout('info', fmt.T('zte-audit.overview.engine_off'),
			fmt.T('zte-audit.overview.engine_off_hint'), [
				aui.button(fmt.T('zte-audit.overview.enable_engine'), {
					kind: 'primary',
					click: function() { view.openSettings(); }
				}),
				aui.button(fmt.T('zte-audit.overview.link_logs'), {
					click: function() { view.setTab('logs'); }
				})
			]));
	}
	else if (st.engine.accel === 'sw') {
		body.push(aui.callout('warn', fmt.T('zte-audit.overview.engine_off'),
			st.engine.degrade_reason || fmt.T('zte-audit.settings.engine.off_warn'), null));
	}

	if (st.running && st.engine.available === false)
		body.push(aui.callout('warn', fmt.T('zte-audit.overview.kernel_unavailable'), null, null));

	if (droppedNode)
		body.push(droppedNode);

	return aui.card(body, 'zaudit-engine-card');
}

function pct(part, total) {
	part = Number(part) || 0;
	total = Number(total) || 0;
	if (total <= 0)
		return 0;
	return Math.round(part * 1000 / total) / 10;
}

function renderKpis(view) {
	var st = view.model.status;
	var devices = view.model.devices || [];
	var domains = aggregate(devices, 'domains');
	var ring = st.ring;
	var droppedTone = ring.dropped > 0 ? 'err' : 'ok';
	var droppedFoot = ring.dropped > 0
		? fmt.tf('zte-audit.status.dropped', fmt.fmtInt(ring.dropped))
		: fmt.T('zte-audit.overview.kpi.dropped_ok');
	var cov = st.coverage || { sampled: 0, with_domain: 0 };
	var qs = st.quic_sampler || { samples: 0, decoded: 0, failed: 0 };
	var covPct = pct(cov.with_domain, cov.sampled);
	var quicPct = pct(qs.decoded, qs.samples);
	var quicFoot = qs.samples > 0
		? fmt.tf('zte-audit.overview.kpi.quic_foot', fmt.fmtInt(qs.decoded),
			fmt.fmtInt(qs.samples), fmt.fmtInt(qs.failed))
		: fmt.T('zte-audit.overview.kpi.quic_none');

	/* Audit-specific KPI row (the POL2 hardware ranking is a separate block). */
	return E('div', { 'class': 'zaudit-kpis' }, [
		aui.kpi(fmt.T('zte-audit.overview.kpi.records'),
			fmt.fmtInt(ring.sampled),
			fmt.tf('zte-audit.overview.kpi.records_foot', fmt.fmtInt(ring.used), fmt.fmtInt(ring.sampled))),
		aui.kpi(fmt.T('zte-audit.overview.kpi.domains'),
			fmt.fmtInt(domains.length),
			fmt.T('zte-audit.overview.kpi.domains_foot')),
		aui.kpi(fmt.T('zte-audit.overview.kpi.domain_coverage'),
			covPct.toFixed(1) + '%',
			fmt.tf('zte-audit.overview.kpi.coverage_foot', fmt.fmtInt(cov.with_domain),
				fmt.fmtInt(cov.sampled))),
		aui.kpi(fmt.T('zte-audit.overview.kpi.quic_decode'),
			quicPct.toFixed(1) + '%',
			quicFoot,
			qs.failed > 0 ? 'warn' : 'ok'),
		aui.kpi(fmt.T('zte-audit.overview.kpi.dropped'),
			fmt.fmtInt(ring.dropped),
			droppedFoot,
			droppedTone)
	]);
}

function renderBlindspots() {
	return aui.callout('info', fmt.T('zte-audit.overview.blindspots'),
		fmt.T('zte-audit.overview.blindspots_hint'), null);
}

function renderRankCard(view, title, items) {
	var body = [ aui.sectionHeader(title, [
		E('span', { 'class': 'zaudit-muted' }, fmt.T('zte-audit.overview.top_hint'))
	]) ];

	if (!items.length) {
		body.push(aui.state('empty', fmt.T('zte-audit.overview.no_top'), null, null));
		return aui.card(body, 'zaudit-rank-card');
	}

	var max = Number(items[0].count) || 1;
	var limit = Math.min(items.length, 8);
	var rows = [];
	for (var i = 0; i < limit; i++) {
		(function(item) {
			rows.push(aui.rankRow(item.name, item.count, max, {
				tone: i === 0 ? 'ok' : (i < 3 ? 'info' : 'neutral'),
				title: fmt.tf('zte-audit.logs.total', fmt.fmtInt(item.count)),
				onClick: function() { view.jumpToLogs({ q: item.name }); }
			}));
		})(items[i]);
	}
	body.push(E('div', { 'class': 'zaudit-rank-list' }, rows));
	return aui.card(body, 'zaudit-rank-card');
}

function renderTop(view) {
	var devices = view.model.devices || [];
	var domains = aggregate(devices, 'domains');
	/* Audit-specific domain/SNI list; hardware/app ranking lives in the
	 * POL2 block above, device profiles in their own tab. */
	return E('div', { 'class': 'zaudit-top-single' }, [
		renderRankCard(view, fmt.T('zte-audit.overview.top_domains'), domains)
	]);
}

function rankSqmLink(view) {
	var url = (typeof view.sqmUrl === 'function') ? view.sqmUrl() : '/cgi-bin/luci/admin/network/zte-sqm';
	return E('a', { 'class': 'cbi-button zaudit-btn', 'href': url },
		fmt.T('zte-audit.overview.rank_open_sqm'));
}

function rankScopeLabel(rank) {
	var raw = String((rank && rank.scope) || '').toLowerCase();
	if (/today|day|daily|24|midnight|since/.test(raw))
		return fmt.T('zte-audit.overview.rank_scope_today');
	if (/snap|live|now|instant|real|current|poll/.test(raw))
		return fmt.T('zte-audit.overview.rank_scope_snapshot');
	/* mac-snap based counters are a point-in-time snapshot by default. */
	return fmt.T('zte-audit.overview.rank_scope_snapshot');
}

function rankWallSeconds(ns) {
	var n = Number(ns);
	if (!isFinite(n) || n <= 0)
		return null;
	if (n > 1e15)
		return Math.floor(n / 1e9);
	if (n > 1e12)
		return Math.floor(n / 1e9);
	return Math.floor(n);
}

function rankUpdatedText(rank, view) {
	var sec = rankWallSeconds(rank && rank.updated_ns);
	if (sec === null)
		sec = Math.floor(((view.model.loadedAt || Date.now()) / 1000));
	return fmt.tf('zte-audit.overview.rank_updated', fmt.fmtClock(sec));
}

function rankRangeButtons(view) {
	var R = view.uiState.rank || { range: 'today' };
	var defs = [
		[ 'today', fmt.T('zte-audit.overview.rank_range_today') ],
		[ '7d', fmt.T('zte-audit.overview.rank_range_7d') ],
		[ '30d', fmt.T('zte-audit.overview.rank_range_30d') ],
		[ 'custom', fmt.T('zte-audit.overview.rank_range_custom') ]
	];
	return defs.map(function(def) {
		return aui.button(def[1], {
			small: true,
			kind: R.range === def[0] ? 'primary' : null,
			disabled: !!R.loading,
			click: function() { view.rankSetRange(def[0]); }
		});
	});
}

function renderRankCustomRange(view) {
	var R = view.uiState.rank || {};
	if (R.range !== 'custom')
		return null;
	var fromInput = aui.input({
		type: 'date',
		value: R.customFrom || '',
		title: fmt.T('zte-audit.overview.rank_range_from'),
		onChange: function(ev) { view.rankSetCustom('from', ev && ev.target ? ev.target.value : ''); }
	});
	var toInput = aui.input({
		type: 'date',
		value: R.customTo || '',
		title: fmt.T('zte-audit.overview.rank_range_to'),
		onChange: function(ev) { view.rankSetCustom('to', ev && ev.target ? ev.target.value : ''); }
	});
	return E('div', { 'class': 'zaudit-rank-custom' }, [
		E('span', { 'class': 'zaudit-rank-custom-lbl zaudit-muted' }, fmt.T('zte-audit.overview.rank_range_from')),
		fromInput,
		E('span', { 'class': 'zaudit-rank-custom-lbl zaudit-muted' }, fmt.T('zte-audit.overview.rank_range_to')),
		toInput,
		aui.button(fmt.T('zte-audit.overview.rank_range_apply'), {
			small: true,
			kind: 'primary',
			disabled: !!R.loading,
			click: function() { view.rankApplyCustom(); }
		})
	]);
}

function renderRankControls(view) {
	return E('div', { 'class': 'zaudit-rank-controls' }, [
		E('div', { 'class': 'zaudit-rank-range-btns' }, rankRangeButtons(view)),
		renderRankCustomRange(view)
	]);
}

function rankRangeSpan(view) {
	var R = view.uiState.rank || {};
	var from = (view.model.rank && view.model.rank.from) || R.from || 0;
	var to = (view.model.rank && view.model.rank.to) || R.to || 0;
	if (!from || !to) {
		var q = (typeof view.rankQuery === 'function') ? view.rankQuery() : null;
		if (q) { from = q.from; to = q.to; }
	}
	if (!from || !to)
		return fmt.T('zte-audit.overview.rank_range_scope_today');
	return fmt.tf('zte-audit.overview.rank_range_scope_span',
		fmt.fmtDate(from) + ' ' + fmt.fmtClock(from),
		fmt.fmtDate(to) + ' ' + fmt.fmtClock(to));
}

function rankRangeText(view) {
	var R = view.uiState.rank || {};
	var span = (R.range === 'today' || R.legacy)
		? fmt.T('zte-audit.overview.rank_range_scope_today')
		: rankRangeSpan(view);
	return fmt.tf('zte-audit.overview.rank_range_scope', span);
}

function renderRankApps(view, rank) {
	var apps = (rank.apps || []).slice(0, 8);
	if (!apps.length)
		return aui.state('empty', fmt.T('zte-audit.overview.rank_empty'),
			fmt.T('zte-audit.overview.rank_empty_hint'), null);
	var max = Number(apps[0].bytes) || 1;
	var rows = apps.map(function(app, i) {
		var title = fmt.tf('zte-audit.overview.rank_hits', fmt.fmtInt(app.hits));
		if (app.queue !== '' && app.queue !== null && app.queue !== undefined)
			title += ' · ' + fmt.tf('zte-audit.devices.queue_n', app.queue);
		if (app.cat)
			title += ' · ' + app.cat;
		var meta = (app.activeSec !== null && app.activeSec !== undefined)
			? fmt.tf('zte-audit.overview.rank_active', fmt.fmtAge(app.activeSec)) : '';
		return aui.rankRow(app.name, app.bytes, max, {
			prefix: icons.el(app.appId),
			tone: i === 0 ? 'ok' : (i < 3 ? 'info' : 'neutral'),
			valueText: fmt.fmtBytes(app.bytes),
			meta: meta,
			title: title,
			onClick: function() { view.jumpToLogs({ q: app.name }); }
		});
	});
	return E('div', { 'class': 'zaudit-rank-list' }, rows);
}

function renderRankQueues(rank) {
	var queues = rank.queues || [];
	if (!queues.length)
		return aui.state('empty', fmt.T('zte-audit.overview.rank_empty'),
			fmt.T('zte-audit.overview.rank_empty_hint'), null);
	var rows = queues.slice(0, 8).map(function(q) {
		return E('tr', {}, [
			E('td', {}, [ aui.tag('info', fmt.tf('zte-audit.devices.queue_n', q.queue)) ]),
			E('td', { 'class': 'zaudit-num' }, fmt.fmtBytes(q.bytes)),
			E('td', { 'class': 'zaudit-num' }, fmt.fmtInt(q.pkts)),
			E('td', { 'class': 'zaudit-num' }, fmt.fmtInt(q.flows)),
			E('td', {}, q.topApp ? fmt.tf('zte-audit.overview.rank_queue_top', q.topApp) : '—')
		]);
	});
	return E('div', { 'class': 'zaudit-table-wrap zaudit-rank-queue-wrap' }, [
		E('table', { 'class': 'zaudit-table zaudit-rank-queue' }, [
			E('thead', {}, [
				E('tr', {}, [
					E('th', {}, fmt.T('zte-audit.overview.rank_queue_col')),
					E('th', { 'class': 'zaudit-num' }, fmt.T('zte-audit.devices.bytes')),
					E('th', { 'class': 'zaudit-num' }, 'pkts'),
					E('th', { 'class': 'zaudit-num' }, 'flows'),
					E('th', {}, fmt.T('zte-audit.overview.rank_app_col'))
				])
			]),
			E('tbody', {}, rows)
		])
	]);
}

function renderRank(view) {
	var rank = view.model.rank;
	var badges = [];
	if (rank && rank.source)
		badges.push(aui.pill('info', fmt.tf('zte-audit.overview.rank_source_raw', rank.source),
			fmt.T('zte-audit.overview.rank_source_tip')));
	if (rank)
		badges.push(aui.pill('neutral', fmt.tf('zte-audit.overview.rank_scope', rankScopeLabel(rank)),
			fmt.T('zte-audit.overview.rank_scope_tip')));
	if (rank && rank.sqmEnabled === true)
		badges.push(aui.pill('ok', fmt.T('zte-audit.overview.rank_sqm_on'), 'sqm_enabled=true'));
	else if (rank && rank.sqmEnabled === false)
		badges.push(aui.pill('warn', fmt.T('zte-audit.overview.rank_sqm_off'), 'sqm_enabled=false'));
	else
		badges.push(aui.pill('neutral', fmt.T('zte-audit.overview.rank_sqm_unknown'), 'sqm_enabled=unknown'));

	var R = view.uiState.rank || {};
	var body = [ aui.sectionHeader(fmt.T('zte-audit.overview.rank_title'), badges) ];
	body.push(renderRankControls(view));
	body.push(E('div', { 'class': 'zaudit-rank-time zaudit-muted' }, [
		E('span', { 'class': 'zaudit-rank-range-txt' }, rankRangeText(view)),
		E('span', { 'class': 'zaudit-rank-updated-txt' }, rankUpdatedText(rank, view))
	]));

	if (R.loading) {
		body.push(aui.loading(fmt.T('zte-audit.overview.rank_loading')));
		return aui.card(body, 'zaudit-rank-block');
	}

	if (R.error) {
		body.push(aui.callout('warn', fmt.T('zte-audit.overview.rank_unavailable'),
			aui.errorText(R.error), [
				aui.button(fmt.T('zte-audit.common.retry'), { click: function() { view.rankReload(); } }),
				rankSqmLink(view)
			]));
		return aui.card(body, 'zaudit-rank-block');
	}

	if (R.legacy)
		body.push(aui.callout('info', fmt.T('zte-audit.overview.rank_legacy_hint'), null, null));

	if (!rank || rank.degraded || (!(rank.apps || []).length && !(rank.queues || []).length)) {
		var emptyActions = [
			aui.button(fmt.T('zte-audit.common.retry'), { click: function() { view.rankReload(); } }),
			rankSqmLink(view)
		];
		var isRange = R.range && R.range !== 'today';
		body.push(aui.state('empty',
			isRange ? fmt.T('zte-audit.overview.rank_range_empty') : fmt.T('zte-audit.overview.rank_unavailable'),
			isRange ? fmt.T('zte-audit.overview.rank_range_empty_hint') : fmt.T('zte-audit.overview.rank_unavailable_hint'),
			emptyActions));
		return aui.card(body, 'zaudit-rank-block');
	}

	if (rank.sqmEnabled === false)
		body.push(aui.callout('warn', fmt.T('zte-audit.overview.rank_sqm_off'),
			fmt.T('zte-audit.overview.rank_sqm_off_hint'), [ rankSqmLink(view) ]));

	body.push(aui.sectionHeader(fmt.T('zte-audit.overview.rank_top_apps'), null));
	body.push(renderRankApps(view, rank));
	body.push(aui.sectionHeader(fmt.T('zte-audit.overview.rank_queues'), null));
	body.push(renderRankQueues(rank));
	body.push(E('div', { 'class': 'zaudit-rank-foot zaudit-btn-row' }, [
		rank.source === 'sqm-readonly'
			? E('span', { 'class': 'zaudit-muted' }, fmt.T('zte-audit.overview.rank_source_sqm'))
			: null,
		rankSqmLink(view)
	]));

	return aui.card(body, 'zaudit-rank-block');
}

function renderFooter(view) {
	var st = view.model.status;
	var parts = [ sourceText(st) ];
	if (view.model.loadedAt) {
		var age = Math.max(0, Math.floor((Date.now() - view.model.loadedAt) / 1000));
		parts.push(fmt.tf('zte-audit.status.updated', fmt.fmtAge(age)));
	}
	if (st.ring.size > 0)
		parts.push(fmt.T('zte-audit.overview.parse_foot'));
	return E('div', { 'class': 'zaudit-footnote' }, parts.join(' · '));
}

function render(view) {
	var children = [
		renderEngineCard(view),
		renderKpis(view),
		renderBlindspots(),
		renderRank(view),
		renderTop(view),
		renderFooter(view)
	].filter(function(n) { return n != null; });
	return E('div', { 'class': 'zaudit-panel zaudit-panel-overview' }, children);
}

return baseclass.extend({
	render: render,
	aggregate: aggregate
});
