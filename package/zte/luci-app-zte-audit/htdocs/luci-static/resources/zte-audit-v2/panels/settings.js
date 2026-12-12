'use strict';
'require baseclass';
'require zte-audit-v2.format as fmt';
'require zte-audit-v2.ui as aui';
'require zte-audit-v2.api as api';

/* Every DOM child goes through the XSS-safe wrapper (text nodes, no innerHTML). */
var E = aui.el;

/*
 * Settings drawer (not a data tab).
 *
 * Engine switches are driven by the backend config_get/config_set pair; no
 * optimistic updates: after saving the drawer re-reads the real state. When
 * the audit service is unreachable the drawer is rendered read-only.
 * The refresh interval is a per-browser preference (localStorage).
 */

function isReadonly(view) {
	var st = view.model.status;
	if (!st || st.mock)
		return true;
	if (api.getMode() === 'down' || api.getMode() === 'mock')
		return true;
	if (view.model.config && view.model.config.available === false)
		return true;
	return false;
}

function group(title, children) {
	return E('div', { 'class': 'zaudit-settings-group' }, [
		E('div', { 'class': 'zaudit-settings-title' }, title),
		E('div', { 'class': 'zaudit-settings-body' }, children)
	]);
}

function engineSection(view, readonly) {
	var draft = view.uiState.settings.draft || {};
	var disabled = readonly || !view.uiState.settings.draft;

	var items = [
		aui.toggleRow(fmt.T('zte-audit.settings.engine.enabled'),
			fmt.T('zte-audit.overview.engine_off_hint'),
			!!draft.enabled, disabled,
			function(checked) { view.settingsDraftSet('enabled', checked); }),
		aui.toggleRow(fmt.T('zte-audit.settings.engine.http'), '',
			!!draft.http, disabled || !draft.enabled,
			function(checked) { view.settingsDraftSet('http', checked); }),
		aui.toggleRow(fmt.T('zte-audit.settings.engine.tls'), '',
			!!draft.tls, disabled || !draft.enabled,
			function(checked) { view.settingsDraftSet('tls', checked); }),
		aui.toggleRow(fmt.T('zte-audit.settings.engine.dns'), '',
			!!draft.dns, disabled || !draft.enabled,
			function(checked) { view.settingsDraftSet('dns', checked); }),
		aui.toggleRow(fmt.T('zte-audit.settings.engine.quic_meta'), '',
			!!draft.quic_meta, disabled || !draft.enabled,
			function(checked) { view.settingsDraftSet('quic_meta', checked); })
	];

	var cfg = view.model.config || {};
	if (cfg.quic_supported) {
		items.push(aui.toggleRow(fmt.T('zte-audit.settings.engine.quic'),
			fmt.T('zte-audit.settings.engine.quic_toggle_hint'),
			!!draft.quic, disabled || !draft.enabled,
			function(checked) { view.settingsDraftSet('quic', checked); }));
		items.push(E('div', { 'class': 'zaudit-hint' },
			fmt.T('zte-audit.settings.engine.quic_hint')));
	}
	else if (cfg.available !== false) {
		items.push(E('div', { 'class': 'zaudit-hint' },
			fmt.T('zte-audit.settings.engine.quic_unsupported')));
	}

	if (view.model.config && view.model.config.available === false) {
		items.push(E('div', { 'class': 'zaudit-hint' }, fmt.T('zte-audit.settings.engine.readonly')));
	}
	else if (view.model.status && view.model.status.engine.accel === 'sw') {
		items.push(aui.callout('warn', fmt.T('zte-audit.settings.engine.off_warn'), null, null));
	}
	return group(fmt.T('zte-audit.settings.section_engine'), items);
}

function refreshSection(view, readonly) {
	var value = api.getRefreshMs();
	var options = api.REFRESH_OPTIONS.map(function(opt) {
		return { value: String(opt.value), label: fmt.T(opt.label), selected: Number(opt.value) === value };
	});
	var select = aui.select({
		options: options,
		disabled: false,
		onChange: function(ev) { view.settingsSetRefresh(ev.target.value); }
	});
	return group(fmt.T('zte-audit.settings.refresh'), [
		aui.field(fmt.T('zte-audit.settings.refresh'), select, fmt.T('zte-audit.settings.refresh.hint'))
	]);
}

function privacySection(view, readonly) {
	var draft = view.uiState.settings.draft || {};
	var disabled = readonly || !view.uiState.settings.draft;
	return group(fmt.T('zte-audit.settings.privacy'), [
		aui.toggleRow(fmt.T('zte-audit.settings.privacy.mask_mac'), '',
			!!draft.mask_mac, disabled,
			function(checked) { view.settingsDraftSet('mask_mac', checked); }),
		aui.toggleRow(fmt.T('zte-audit.settings.privacy.mask_ip'), '',
			!!draft.mask_ip, disabled,
			function(checked) { view.settingsDraftSet('mask_ip', checked); }),
		E('div', { 'class': 'zaudit-hint' }, fmt.T('zte-audit.settings.privacy.hint'))
	]);
}

function bufferSection(view, readonly) {
	var st = view.model.status;
	var ring = st ? st.ring : { size: 0, used: 0, dropped: 0, sampled: 0, pct: 0 };
	var cfg = view.model.config || {};
	var size = ring.size || cfg.ring_size || 0;
	return group(fmt.T('zte-audit.settings.buffer'), [
		E('div', { 'class': 'zaudit-kv-list' }, [
			aui.kv(fmt.T('zte-audit.settings.buffer.size'), fmt.fmtInt(size)),
			aui.kv(fmt.T('zte-audit.settings.buffer.used'), fmt.fmtInt(ring.used)),
			aui.kv(fmt.T('zte-audit.settings.buffer.dropped'), fmt.fmtInt(ring.dropped))
		]),
		aui.progress(ring.pct, ring.pct >= 90 ? 'warn' : 'ok',
			fmt.fmtInt(ring.used) + ' / ' + fmt.fmtInt(size)),
		E('div', { 'class': 'zaudit-btn-row' }, [
			aui.button(fmt.T('zte-audit.settings.buffer.clear'), {
				kind: 'danger',
				disabled: readonly,
				click: function() { view.settingsClear(); }
			})
		])
	]);
}

function persistSection(view, readonly) {
	var draft = view.uiState.settings.draft || {};
	var disabled = readonly || !view.uiState.settings.draft;
	var st = view.model.status || {};
	var p = st.persist || {};

	function numberRow(label, key, min, max, value, hint) {
		return aui.field(label, aui.input({
			type: 'number',
			value: value,
			disabled: disabled || !draft.persist,
			onInput: function(ev) {
				var v = parseInt(ev && ev.target && ev.target.value, 10);
				if (!isFinite(v))
					return;
				view.settingsDraftSet(key, Math.max(min, Math.min(max, v)));
			}
		}), hint);
	}

	var items = [
		aui.toggleRow(fmt.T('zte-audit.settings.persist.enabled'),
			fmt.T('zte-audit.settings.persist.hint'),
			!!draft.persist, disabled,
			function(checked) { view.settingsDraftSet('persist', checked); }),
		numberRow(fmt.T('zte-audit.settings.persist.retain_days'),
			'retain_days', 1, 30, draft.retain_days,
			fmt.T('zte-audit.settings.persist.retain_hint')),
		numberRow(fmt.T('zte-audit.settings.persist.max_mb'),
			'max_mb', 1, 128, draft.max_mb,
			fmt.T('zte-audit.settings.persist.max_hint')),
		E('div', { 'class': 'zaudit-hint' },
			fmt.T('zte-audit.settings.persist.nand_hint'))
	];

	if (p && p.enabled) {
		items.push(E('div', { 'class': 'zaudit-kv-list' }, [
			aui.kv(fmt.T('zte-audit.settings.persist.state'), fmt.T('zte-audit.settings.persist.on')),
			aui.kv(fmt.T('zte-audit.settings.persist.records'), fmt.fmtInt(p.records)),
			aui.kv(fmt.T('zte-audit.settings.persist.files'), fmt.fmtInt(p.files)),
			aui.kv(fmt.T('zte-audit.settings.persist.bytes'), fmt.fmtBytes(p.bytes)),
			aui.kv(fmt.T('zte-audit.settings.persist.dropped'), fmt.fmtInt(p.dropped)),
			aui.kv(fmt.T('zte-audit.settings.persist.errors'), fmt.fmtInt(p.errors)),
			aui.kv(fmt.T('zte-audit.settings.persist.dir'), p.dir || '—')
		]));
		if (p.last_error)
			items.push(aui.callout('warn', fmt.T('zte-audit.settings.persist.error'), p.last_error, null));
	}

	return group(fmt.T('zte-audit.settings.persist'), items);
}

function aboutSection(view) {
	var st = view.model.status;
	var version = (st && st.version) ? st.version : fmt.T('zte-audit.common.unknown');
	var updated = '—';
	if (view.model.loadedAt) {
		var age = Math.max(0, Math.floor((Date.now() - view.model.loadedAt) / 1000));
		updated = fmt.fmtAge(age);
	}
	return group(fmt.T('zte-audit.settings.about'), [
		E('div', { 'class': 'zaudit-kv-list' }, [
			aui.kv(fmt.T('zte-audit.settings.about.version'), version),
			aui.kv(fmt.T('zte-audit.settings.about.updated'), updated)
		]),
		E('div', { 'class': 'zaudit-hint' }, fmt.T('zte-audit.settings.about.data_source'))
	]);
}

function render(view) {
	var S = view.uiState.settings;
	if (!S.open)
		return '';

	var readonly = isReadonly(view);
	var st = view.model.status;

	var content = [];
	if (S.loading)
		content.push(aui.loading(fmt.T('zte-audit.common.loading')));
	else {
		if (S.error)
			content.push(aui.callout('err', fmt.T('zte-audit.common.error'), aui.errorText(S.error), null));
		if (readonly)
			content.push(aui.callout('warn', fmt.T('zte-audit.settings.readonly_note'), null, null));
		content.push(engineSection(view, readonly));
		content.push(refreshSection(view, readonly));
		content.push(privacySection(view, readonly));
		content.push(persistSection(view, readonly));
		content.push(bufferSection(view, readonly));
		content.push(aboutSection(view));
	}

	var footerButtons = [];
	if (!readonly && !S.loading) {
		footerButtons.push(aui.button(S.saving ? fmt.T('zte-audit.common.loading') : fmt.T('zte-audit.settings.save'), {
			kind: 'primary',
			disabled: S.saving,
			click: function() { view.settingsSave(); }
		}));
	}
	footerButtons.push(aui.button(fmt.T('zte-audit.settings.close'), {
		click: function() { view.closeSettings(); }
	}));

	var drawer = E('aside', {
		'class': 'zaudit-drawer',
		'role': 'dialog',
		'aria-modal': 'true',
		'aria-label': fmt.T('zte-audit.settings.title')
	}, [
		E('div', { 'class': 'zaudit-drawer-hd' }, [
			E('div', { 'class': 'zaudit-drawer-title' }, fmt.T('zte-audit.settings.title')),
			aui.button(fmt.T('zte-audit.common.close'), {
				click: function() { view.closeSettings(); }
			})
		]),
		E('div', { 'class': 'zaudit-drawer-body' }, content),
		E('div', { 'class': 'zaudit-drawer-ft' }, footerButtons)
	]);

	return E('div', { 'class': 'zaudit-drawer-layer' }, [
		E('div', {
			'class': 'zaudit-drawer-mask',
			'click': function() { view.closeSettings(); }
		}),
		drawer
	]);
}

return baseclass.extend({
	render: render,
	isReadonly: isReadonly
});
