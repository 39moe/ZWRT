// SPDX-License-Identifier: GPL-2.0-only
'use strict';
'require view';
'require dom';
'require form';
'require ui';
'require zmesh.api as api';

function encLabel(enc) {
	var m = {
		'sae-mixed': _('WPA2-PSK / WPA3-SAE Mixed'),
		'sae': _('WPA3-SAE Personal'),
		'psk2': _('WPA2-PSK (CCMP)'),
		'none': _('Open (No Encryption)')
	};
	return m[enc] || String(enc || 'sae-mixed');
}

function bandSummary(bands) {
	var map = { '2g': '2.4G', '5g': '5G', '5gh': '5G-H', '6g': '6G' };
	var toks = String(bands || '2g 5g').trim().split(/\s+/).filter(Boolean);
	return toks.map(function(b) { return map[b] || b.toUpperCase(); }).join(' / ') || '2.4G / 5G';
}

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

	openProfileModal: function(prof, ac, container) {
		var self = this;
		var isEdit = !!(prof && prof.id && !prof.synthesized);
		var curBands = String((prof && prof.bands) || '2g 5g 5gh 6g').split(/\s+/);
		var data = {
			prof: {
				enabled: (!prof || prof.enabled !== false) ? '1' : '0',
				ssid: (prof && prof.ssid) ? String(prof.ssid) : '',
				encryption: (prof && prof.encryption) ? String(prof.encryption) : 'sae-mixed',
				passphrase: '',
				vlan_id: String((prof && prof.vlan_id != null) ? prof.vlan_id : 0),
				band_2g: curBands.indexOf('2g') >= 0 ? '1' : '0',
				band_5g: curBands.indexOf('5g') >= 0 ? '1' : '0',
				band_5gh: curBands.indexOf('5gh') >= 0 ? '1' : '0',
				band_6g: curBands.indexOf('6g') >= 0 ? '1' : '0',
				l2_isolate: (prof && prof.l2_isolate) ? '1' : '0',
				hidden: (prof && prof.hidden) ? '1' : '0',
				roam_11k: (!prof || prof.roam_11k !== false) ? '1' : '0',
				roam_11v: (!prof || prof.roam_11v !== false) ? '1' : '0',
				roam_11r: (prof && prof.roam_11r) ? String(prof.roam_11r) : 'auto',
				auto_subnet: (prof && prof.auto_subnet) ? '1' : '0',
				subnet_cidr: (prof && prof.subnet_cidr) ? String(prof.subnet_cidr) : '',
				down_limit_kbps: String((prof && prof.down_limit_kbps) || 0),
				up_limit_kbps: String((prof && prof.up_limit_kbps) || 0)
			}
		};

		var m = new form.JSONMap(data, null);
		var s = m.section(form.NamedSection, 'prof', 'wlan_profile');
		var errEl = E('div', { 'class': 'alert-message warning', 'style': 'display:none;margin-bottom:10px;' });
		var o;

		o = s.option(form.Flag, 'enabled', _('Enable Wireless Network'));
		o.rmempty = false;

		o = s.option(form.Value, 'ssid', _('SSID (Network Name)'));
		o.rmempty = false;
		o.placeholder = 'ZTE-Enterprise';

		o = s.option(form.ListValue, 'encryption', _('Security Mode'));
		o.value('sae-mixed', _('WPA2-PSK / WPA3-SAE Mixed'));
		o.value('sae', _('WPA3-SAE Personal'));
		o.value('psk2', _('WPA2-PSK (CCMP)'));
		o.value('none', _('Open (No Encryption)'));

		o = s.option(form.Value, 'passphrase', _('Wi-Fi Passphrase'));
		o.password = true;
		o.rmempty = true;
		o.placeholder = (prof && prof.has_passphrase) ?
			_('Stored (leave empty to keep existing passphrase)') : _('8..63 characters');
		o.depends('encryption', 'sae-mixed');
		o.depends('encryption', 'sae');
		o.depends('encryption', 'psk2');

		o = s.option(form.Value, 'vlan_id', _('802.1Q VLAN ID'));
		o.datatype = 'range(0,4094)';
		o.rmempty = false;
		o.description = _('0 = Untagged primary bridge (br-lan); 1..4094 = Tagged 802.1Q enterprise / guest / IoT VLAN.');

		o = s.option(form.Flag, 'auto_subnet', _('Auto-Provision Isolated L3 Gateway & DHCP'));
		o.rmempty = false;
		o.description = _('Automatically create br-lan.<VID> gateway interface, DHCP pool, and WAN-only firewall zone on the AC gateway.');

		o = s.option(form.Value, 'subnet_cidr', _('Gateway Subnet CIDR (Optional)'));
		o.placeholder = '192.168.20.1/24';
		o.depends('auto_subnet', '1');

		o = s.option(form.Flag, 'band_2g', _('Broadcast on 2.4 GHz'));
		o.rmempty = false;
		o = s.option(form.Flag, 'band_5g', _('Broadcast on 5 GHz'));
		o.rmempty = false;
		o = s.option(form.Flag, 'band_5gh', _('Broadcast on 5 GHz High'));
		o.rmempty = false;
		o = s.option(form.Flag, 'band_6g', _('Broadcast on 6 GHz'));
		o.rmempty = false;

		o = s.option(form.Flag, 'l2_isolate', _('Client L2 Isolation (AP Isolation)'));
		o.rmempty = false;

		o = s.option(form.Flag, 'hidden', _('Hide SSID Broadcast'));
		o.rmempty = false;

		o = s.option(form.ListValue, 'roam_11r', _('802.11r Fast BSS Transition'));
		o.value('auto', _('Auto (Orthogonal MDID per VLAN, safe heterogenous fallback)'));
		o.value('1', _('Force Enabled'));
		o.value('0', _('Disabled (802.11k/v only)'));

		o = s.option(form.Flag, 'roam_11k', _('802.11k Neighbor Reports'));
		o.rmempty = false;
		o = s.option(form.Flag, 'roam_11v', _('802.11v BSS Transition Management'));
		o.rmempty = false;

		o = s.option(form.Value, 'down_limit_kbps', _('Per-SSID Download Limit (kbps, 0 = unlimited)'));
		o.datatype = 'uinteger';
		o.rmempty = false;

		o = s.option(form.Value, 'up_limit_kbps', _('Per-SSID Upload Limit (kbps, 0 = unlimited)'));
		o.datatype = 'uinteger';
		o.rmempty = false;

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
						var d = data.prof;
						var bands = [];
						if (d.band_2g === '1') bands.push('2g');
						if (d.band_5g === '1') bands.push('5g');
						if (d.band_5gh === '1') bands.push('5gh');
						if (d.band_6g === '1') bands.push('6g');
						if (!bands.length) {
							errEl.textContent = _('Select at least one radio frequency band.');
							errEl.style.display = '';
							return;
						}
						cancelBtn.disabled = true;
						saveBtn.disabled = true;
						saveBtn.classList.add('spinning');
						return api.saveAcProfile({
							id: (prof && prof.id) ? prof.id : '',
							enabled: d.enabled === '1',
							ssid: d.ssid,
							encryption: d.encryption,
							passphrase: d.passphrase || '',
							keep_passphrase: !!(prof && prof.has_passphrase && !d.passphrase),
							vlan_id: Number(d.vlan_id || 0),
							bands: bands.join(' '),
							l2_isolate: d.l2_isolate === '1',
							hidden: d.hidden === '1',
							roam_11k: d.roam_11k === '1',
							roam_11v: d.roam_11v === '1',
							roam_11r: d.roam_11r,
							auto_subnet: d.auto_subnet === '1',
							subnet_cidr: d.subnet_cidr || '',
							down_limit_kbps: Number(d.down_limit_kbps || 0),
							up_limit_kbps: Number(d.up_limit_kbps || 0)
						}).then(function(res) {
							cancelBtn.disabled = false;
							saveBtn.disabled = false;
							saveBtn.classList.remove('spinning');
							if (!res || res.ok === false) {
								errEl.textContent = (res && res.error) ? String(res.error) : _('Failed to save wireless network profile.');
								errEl.style.display = '';
								return;
							}
							ui.hideModal();
							ui.addTimeLimitedNotification(null, E('p', {}, [ _('Wireless network profile saved and reconciled.') ]), 3000, 'notice');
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
			}, _('Save & Reconcile'));

			ui.showModal(isEdit ? _('Edit Wireless Network Profile') : _('Add Wireless Network Profile'), [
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
		var profiles = Array.isArray(d.uci_profiles) ? d.uci_profiles : [];
		var baseMdid = String(d.base_mdid || '5a4d').toUpperCase();

		var rows = profiles.map(function(p) {
			var vid = Number(p.vlan_id || 0);
			var vlanBadge = vid > 0 ?
				api.pill('accent', 'VLAN ' + vid + (p.auto_subnet ? ' · L3' : '')) :
				api.pill('muted', _('Untagged (Native)'));
			var stBadge = (p.enabled !== false) ? api.pill('ok', _('Enabled')) : api.pill('muted', _('Disabled'));
			var rateTxt = (Number(p.down_limit_kbps || 0) > 0 || Number(p.up_limit_kbps || 0) > 0) ?
				(Number(p.down_limit_kbps || 0) + ' / ' + Number(p.up_limit_kbps || 0) + ' kbps') : _('Unlimited');

			return E('tr', {}, [
				E('td', {}, [
					E('strong', {}, [ String(p.ssid || '-') ]),
					E('div', { 'class': 'zmesh-sub' }, [ 'ID: ' + String(p.id || '-') + (p.l2_isolate ? (' · ' + _('L2 Isolated')) : '') ])
				]),
				E('td', {}, [ vlanBadge ]),
				E('td', {}, [ String(encLabel(p.encryption)) ]),
				E('td', {}, [ String(bandSummary(p.bands)) ]),
				E('td', {}, [ String(rateTxt) ]),
				E('td', {}, [ stBadge ]),
				E('td', { 'style': 'white-space:nowrap;' }, [
					E('button', {
						'type': 'button',
						'class': 'zmesh-btn zmesh-btn-sm',
						'click': function() { self.openProfileModal(p, d, container); }
					}, _('Edit')),
					' ',
					(!p.synthesized && profiles.length > 1) ? E('button', {
						'type': 'button',
						'class': 'zmesh-btn zmesh-btn-sm zmesh-btn-danger',
						'click': function() {
							api.confirmModal(
								_('Delete Wireless Profile'),
								_('Delete wireless network profile [') + String(p.ssid || p.id) + _('] from all bound AP groups?'),
								_('Delete'),
								function() {
									return api.deleteAcProfile({ id: p.id }).then(function(res) {
										if (res && res.ok === false) {
											ui.addTimeLimitedNotification(null, E('p', {}, [ String(res.error || _('Delete failed')) ]), 4000, 'danger');
											return;
										}
										ui.addTimeLimitedNotification(null, E('p', {}, [ _('Wireless profile deleted.') ]), 2800, 'notice');
										self.reloadView(container);
									});
								}
							);
						}
					}, _('Delete')) : ''
				])
			]);
		});

		return E('div', { 'class': 'zmesh-root' }, [
			E('div', { 'class': 'zmesh-card' }, [
				E('div', { 'class': 'zmesh-head' }, [
					E('div', {}, [
						E('h3', { 'class': 'zmesh-title' }, _('Enterprise Wireless Networks & 802.1Q VLANs')),
						E('div', { 'class': 'zmesh-sub' }, _('Declarative multi-SSID templates (wlan_profile) with orthogonal 802.11r Mobility Domains per VLAN and automatic heterogeneous AP degradation.'))
					]),
					E('div', { 'style': 'display:flex;gap:8px;flex-wrap:wrap;' }, [
						E('button', {
							'type': 'button',
							'class': 'zmesh-btn zmesh-btn-sm',
							'click': function() {
								api.acReconcile({ force: true }).then(function(r) {
									if (r && r.ok === false)
										ui.addTimeLimitedNotification(null, E('p', {}, [ String(r.error || _('Reconcile failed')) ]), 4000, 'danger');
									else
										ui.addTimeLimitedNotification(null, E('p', {}, [ _('6-domain AC reconciliation triggered.') ]), 2800, 'notice');
									self.reloadView(container);
								});
							}
						}, _('Force Reconcile')),
						E('button', {
							'type': 'button',
							'class': 'zmesh-btn zmesh-btn-sm zmesh-btn-primary',
							'click': function() { self.openProfileModal(null, d, container); }
						}, _('Add Wireless Network'))
					])
				]),
				E('div', { 'class': 'zmesh-stats' }, [
					E('div', { 'class': 'zmesh-stat' }, [
						E('div', { 'class': 'zmesh-stat-k' }, _('Configured Profiles')),
						E('div', { 'class': 'zmesh-stat-v' }, [ String(profiles.length) + ' / 8' ])
					]),
					E('div', { 'class': 'zmesh-stat' }, [
						E('div', { 'class': 'zmesh-stat-k' }, _('Management Bridge / VLAN')),
						E('div', { 'class': 'zmesh-stat-v' }, [ String(d.bridge || 'br-lan') + ' · VLAN ' + String(d.mgmt_vlan || 1) ])
					]),
					E('div', { 'class': 'zmesh-stat' }, [
						E('div', { 'class': 'zmesh-stat-k' }, _('Base 802.11r MDID')),
						E('div', { 'class': 'zmesh-stat-v' }, [ '0x' + baseMdid ])
					]),
					E('div', { 'class': 'zmesh-stat' }, [
						E('div', { 'class': 'zmesh-stat-k' }, _('Local Gateway 6-Domain State')),
						E('div', { 'class': 'zmesh-stat-v' }, [
							(d.local_domains && d.local_domains.length) ? api.renderDomainBadges(d.local_domains) : _('Standby')
						])
					])
				]),
				E('div', { 'class': 'zmesh-ac-table-wrap' }, [
					E('table', { 'class': 'zmesh-ac-table' }, [
						E('thead', {}, [
							E('tr', {}, [
								E('th', {}, _('SSID / Profile ID')),
								E('th', {}, _('802.1Q VLAN')),
								E('th', {}, _('Security')),
								E('th', {}, _('Radio Bands')),
								E('th', {}, _('Rate Limit (Down/Up)')),
								E('th', {}, _('Status')),
								E('th', {}, _('Actions'))
							])
						]),
						E('tbody', {}, rows.length ? rows : [
							E('tr', {}, [
								E('td', { 'colspan': '7', 'class': 'zmesh-sub' }, _('No wireless profiles configured yet. Click “Add Wireless Network” to create one.'))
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
