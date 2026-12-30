// SPDX-License-Identifier: GPL-2.0-only
'use strict';
'require view';
'require dom';
'require form';
'require ui';
'require zmesh.api as api';

return view.extend({
	load: function() {
		api.ensureCss();
		return api.ensureI18n().then(function() {
			return L.resolveDefault(api.getAcOverview(), {});
		});
	},

	reloadView: function(container) {
		var self = this;
		return L.resolveDefault(api.getAcOverview(), {}).then(function(ac) {
			dom.content(container, self.renderBody(ac, container));
		});
	},

	openGuardModal: function(ac, container) {
		var self = this;
		var g = (ac && ac.guard) || {};
		var groups = Array.isArray(ac && ac.uci_groups) ? ac.uci_groups : [ { id: 'default', name: 'default' } ];
		var data = {
			guard: {
				mgmt_vlan: String((ac && ac.mgmt_vlan) || 1),
				default_group: String((ac && ac.default_group) || 'default'),
				wids_passive_enable: (g.wids_passive_enable !== false) ? '1' : '0',
				poe_watchdog_max_resets_24h: String(g.poe_watchdog_max_resets_24h || 3),
				acl_mode: String(g.acl_mode || 'disabled'),
				acl_macs: (Array.isArray(g.acl_macs) ? g.acl_macs : []).join('\n')
			}
		};

		var m = new form.JSONMap(data, null);
		var s = m.section(form.NamedSection, 'guard', 'ac_guard');
		var errEl = E('div', { 'class': 'alert-message warning', 'style': 'display:none;margin-bottom:10px;' });
		var o;

		o = s.option(form.Value, 'mgmt_vlan', _('AC Management VLAN ID'));
		o.datatype = 'range(1,4094)';
		o.rmempty = false;

		o = s.option(form.ListValue, 'default_group', _('Default AP Group for New Nodes'));
		groups.forEach(function(gr) {
			o.value(gr.id, String(gr.name || gr.id));
		});

		o = s.option(form.Flag, 'wids_passive_enable', _('Enable Passive WIDS Spoofed-SSID Detection'));
		o.rmempty = false;
		o.description = _('2-cycle confirmed passive rogue SSID detection with multi-VAP LA-bit/±16 BSSID exemption (0 active deauth frames transmitted).');

		o = s.option(form.Value, 'poe_watchdog_max_resets_24h', _('PoE Watchdog 24h Max Power-Cycle Cap'));
		o.datatype = 'range(1,10)';
		o.rmempty = false;

		o = s.option(form.ListValue, 'acl_mode', _('Global Wireless MAC ACL Policy'));
		o.value('disabled', _('Disabled'));
		o.value('deny', _('Blacklist (Deny Listed MACs)'));
		o.value('allow', _('Whitelist (Allow Only Listed MACs)'));

		o = s.option(form.TextValue, 'acl_macs', _('MAC Address List (One Unicast MAC per Line, max 256)'));
		o.rows = 6;
		o.rmempty = true;
		o.depends('acl_mode', 'deny');
		o.depends('acl_mode', 'allow');

		return m.render().then(function(mapEl) {
			var cancelBtn = E('button', {
				'type': 'button',
				'class': 'btn cbi-button cbi-button-neutral',
				'click': ui.hideModal
			}, _('Cancel'));

			var saveBtn = E('button', {
				'type': 'button',
				'class': 'btn cbi-button cbi-button-positive',
				'click': ui.createHandlerFn(self, function() {
					errEl.style.display = 'none';
					return m.save(null, true).then(function() {
						var d = data.guard;
						cancelBtn.disabled = true;
						saveBtn.disabled = true;
						saveBtn.classList.add('spinning');
						return api.saveAcGuard({
							mgmt_vlan: Number(d.mgmt_vlan || 1),
							default_group: d.default_group || 'default',
							wids_passive_enable: d.wids_passive_enable === '1',
							poe_watchdog_max_resets_24h: Number(d.poe_watchdog_max_resets_24h || 3),
							acl_mode: d.acl_mode,
							acl_macs: d.acl_macs || ''
						}).then(function(res) {
							cancelBtn.disabled = false;
							saveBtn.disabled = false;
							saveBtn.classList.remove('spinning');
							if (!res || res.ok === false) {
								errEl.textContent = (res && res.error) ? String(res.error) : _('Failed to save AC access guard policy.');
								errEl.style.display = '';
								return;
							}
							ui.hideModal();
							ui.addTimeLimitedNotification(null, E('p', {}, [ _('AC security & access guard policy saved.') ]), 3000, 'notice');
							self.reloadView(container);
						}).catch(function(err) {
							cancelBtn.disabled = false;
							saveBtn.disabled = false;
							saveBtn.classList.remove('spinning');
							errEl.textContent = api.safeErrorText(err, _('Operation failed. Please try again.'));
							errEl.style.display = '';
						});
					}).catch(function(err) {
						errEl.textContent = api.safeErrorText(err, _('Please check invalid fields.'));
						errEl.style.display = '';
					});
				})
			}, _('Save Security Policy'));

			ui.showModal(_('Edit AC Security & Access Guard'), [
				E('div', { 'class': 'zmesh-modal' }, [
					errEl,
					mapEl,
					E('div', { 'class': 'button-row' }, [
						cancelBtn,
						saveBtn
					])
				])
			], 'cbi-modal');
		});
	},

	renderBody: function(ac, container) {
		var self = this;
		var d = ac || {};
		var g = d.guard || {};
		var alerts = Array.isArray(d.wids_alerts) ? d.wids_alerts : [];
		var activeCnt = Number(d.active_wids_alerts || 0);
		var aclMacs = Array.isArray(g.acl_macs) ? g.acl_macs : [];
		var aclLabel = g.acl_mode === 'deny' ? _('Blacklist (Deny)') :
			(g.acl_mode === 'allow' ? _('Whitelist (Allow)') : _('Disabled'));

		return E('div', { 'class': 'zmesh-root' }, [
			E('div', { 'class': 'zmesh-card' }, [
				E('div', { 'class': 'zmesh-head' }, [
					E('div', {}, [
						E('h3', { 'class': 'zmesh-title' }, _('Passive WIDS Rogue-SSID Inspection & Wireless Access Guard')),
						E('div', { 'class': 'zmesh-sub' }, _('Monitors neighbor scans across all managed APs for spoofed enterprise SSIDs (strictly passive: 0 deauthentication frames sent) and enforces cluster-wide MAC ACLs.'))
					]),
					E('div', { 'style': 'display:flex;gap:8px;flex-wrap:wrap;' }, [
						activeCnt > 0 ? E('button', {
							'type': 'button',
							'class': 'zmesh-btn zmesh-btn-sm',
							'click': function() {
								api.acWidsAck({ all: true }).then(function() {
									ui.addTimeLimitedNotification(null, E('p', {}, [ _('All active WIDS alerts acknowledged.') ]), 2600, 'notice');
									self.reloadView(container);
								});
							}
						}, _('Acknowledge All Alerts')) : '',
						E('button', {
							'type': 'button',
							'class': 'zmesh-btn zmesh-btn-sm zmesh-btn-primary',
							'click': function() { self.openGuardModal(d, container); }
						}, _('Configure Access Guard'))
					])
				]),
				E('div', { 'class': 'zmesh-stats' }, [
					E('div', { 'class': 'zmesh-stat' }, [
						E('div', { 'class': 'zmesh-stat-k' }, _('Passive WIDS Engine')),
						E('div', { 'class': 'zmesh-stat-v' }, [
							(g.wids_passive_enable !== false) ? api.pill('ok', _('Active (0 Deauth TX)')) : api.pill('muted', _('Disabled'))
						])
					]),
					E('div', { 'class': 'zmesh-stat' }, [
						E('div', { 'class': 'zmesh-stat-k' }, _('Unacknowledged Alerts')),
						E('div', { 'class': 'zmesh-stat-v' }, [
							activeCnt > 0 ? api.pill('err', String(activeCnt) + ' ' + _('Active')) : api.pill('ok', '0')
						])
					]),
					E('div', { 'class': 'zmesh-stat' }, [
						E('div', { 'class': 'zmesh-stat-k' }, _('Global MAC ACL')),
						E('div', { 'class': 'zmesh-stat-v' }, [ String(aclLabel) + ' (' + String(aclMacs.length) + ')' ])
					]),
					E('div', { 'class': 'zmesh-stat' }, [
						E('div', { 'class': 'zmesh-stat-k' }, _('PoE Watchdog 24h Cap')),
						E('div', { 'class': 'zmesh-stat-v' }, [ String(g.poe_watchdog_max_resets_24h || 3) + ' ' + _('cycles / 24h') ])
					])
				]),
				E('div', { 'class': 'zmesh-ac-table-wrap' }, [
					E('table', { 'class': 'zmesh-ac-table' }, [
						E('thead', {}, [
							E('tr', {}, [
								E('th', {}, _('Spoofed SSID')),
								E('th', {}, _('Rogue BSSID')),
								E('th', {}, _('Channel / RSSI')),
								E('th', {}, _('Detector AP')),
								E('th', {}, _('Consecutive Cycles')),
								E('th', {}, _('Status')),
								E('th', {}, _('Action'))
							])
						]),
						E('tbody', {}, alerts.length ? alerts.map(function(a) {
							var isAct = !!(a.active && !a.acknowledged);
							return E('tr', {}, [
								E('td', {}, [ E('strong', {}, [ String(a.spoofed_ssid || '-') ]) ]),
								E('td', { 'style': 'font-family:var(--zmesh-mono);' }, [ String(a.rogue_bssid || '-') ]),
								E('td', {}, [ 'CH ' + String(a.channel || '-') + ' · ' + String(a.rssi_dbm || '-') + ' dBm' ]),
								E('td', { 'style': 'font-family:var(--zmesh-mono);' }, [ String(a.detector_al || '-') ]),
								E('td', {}, [ String(a.consecutive_hits || 0) ]),
								E('td', {}, [
									a.acknowledged ? api.pill('muted', _('Acknowledged')) :
									(isAct ? api.pill('err', _('Confirmed Rogue')) : api.pill('warn', _('Observing (1st Cycle)')))
								]),
								E('td', {}, [
									(!a.acknowledged && a.rogue_bssid) ? E('button', {
										'type': 'button',
										'class': 'zmesh-btn zmesh-btn-sm',
										'click': function() {
											api.acWidsAck({ bssid: a.rogue_bssid }).then(function() {
												self.reloadView(container);
											});
										}
									}, _('Acknowledge')) : '-'
								])
							]);
						}) : [
							E('tr', {}, [
								E('td', { 'colspan': '7', 'class': 'zmesh-sub' }, _('No spoofed rogue SSIDs detected across managed APs.'))
							])
						])
					])
				])
			])
		]);
	},

	render: function(ac) {
		var container = E('div');
		dom.content(container, this.renderBody(ac, container));
		return container;
	},

	handleSaveApply: null,
	handleSave: null,
	handleReset: null
});
