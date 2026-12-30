// SPDX-License-Identifier: GPL-2.0-only
'use strict';
'require view';
'require dom';
'require form';
'require ui';
'require zmesh.api as api';

function rrmBandText(b, sb) {
	if (Number(b) === 0)
		return '2.4G';
	if (Number(b) === 1)
		return Number(sb) === 1 ? '5G-H' : '5G';
	if (Number(b) === 2)
		return '6G';
	return String(b);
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

	openGroupModal: function(grp, ac, container) {
		var self = this;
		var isEdit = !!(grp && grp.id);
		var allProfs = Array.isArray(ac && ac.uci_profiles) ? ac.uci_profiles : [];
		var bound = Array.isArray(grp && grp.profiles) ? grp.profiles : allProfs.map(function(p) { return p.id; });
		var data = {
			grp: {
				id: (grp && grp.id) ? String(grp.id) : '',
				name: (grp && grp.name) ? String(grp.name) : '',
				balance_enable: (grp && grp.balance_enable) ? '1' : '0',
				soft_max_sta: String((grp && grp.soft_max_sta) || 32),
				chan_util_limit: String((grp && grp.chan_util_limit) || 75)
			}
		};
		allProfs.forEach(function(p) {
			data.grp['p_' + p.id] = (bound.indexOf(p.id) >= 0) ? '1' : '0';
		});

		var m = new form.JSONMap(data, null);
		var s = m.section(form.NamedSection, 'grp', 'ap_group');
		var errEl = E('div', { 'class': 'alert-message warning', 'style': 'display:none;margin-bottom:10px;' });
		var o;

		if (!isEdit) {
			o = s.option(form.Value, 'id', _('Group Identifier'));
			o.placeholder = 'floor2_office';
			o.rmempty = true;
		}

		o = s.option(form.Value, 'name', _('Group Display Name'));
		o.rmempty = false;
		o.placeholder = _('2F Office Zone');

		allProfs.forEach(function(p) {
			var fo = s.option(form.Flag, 'p_' + p.id,
				_('Bind SSID:') + ' ' + String(p.ssid) + (Number(p.vlan_id || 0) > 0 ? (' (VLAN ' + p.vlan_id + ')') : ''));
			fo.rmempty = false;
		});

		o = s.option(form.Flag, 'balance_enable', _('Enable Neighbor-Guarded Soft Load Balancing'));
		o.rmempty = false;
		o.description = _('Uses pure 802.11v soft BTM (disassoc_imminent=0) only when STA >= -70 dBm and target AP headroom >= 4 STAs (300s per-STA cooldown, zero forced kicks).');

		o = s.option(form.Value, 'soft_max_sta', _('Soft Max Associated Clients per Radio'));
		o.datatype = 'range(4,256)';
		o.rmempty = false;

		o = s.option(form.Value, 'chan_util_limit', _('Channel Utilization Trigger (%)'));
		o.datatype = 'range(30,98)';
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
						var d = data.grp;
						var sel = [];
						allProfs.forEach(function(p) {
							if (d['p_' + p.id] === '1')
								sel.push(p.id);
						});
						if (!sel.length && allProfs.length) {
							errEl.textContent = _('Bind at least one wireless network profile to this AP group.');
							errEl.style.display = '';
							return;
						}
						cancelBtn.disabled = true;
						saveBtn.disabled = true;
						saveBtn.classList.add('spinning');
						return api.saveAcGroup({
							id: isEdit ? grp.id : (d.id || ''),
							name: d.name,
							profiles: sel,
							balance_enable: d.balance_enable === '1',
							soft_max_sta: Number(d.soft_max_sta || 32),
							chan_util_limit: Number(d.chan_util_limit || 75)
						}).then(function(res) {
							cancelBtn.disabled = false;
							saveBtn.disabled = false;
							saveBtn.classList.remove('spinning');
							if (!res || res.ok === false) {
								errEl.textContent = (res && res.error) ? String(res.error) : _('Failed to save AP group.');
								errEl.style.display = '';
								return;
							}
							ui.hideModal();
							ui.addTimeLimitedNotification(null, E('p', {}, [ _('AP group policy saved and reconciled.') ]), 3000, 'notice');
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
			}, _('Save Group'));

			ui.showModal(isEdit ? _('Edit AP Policy Group') : _('Add AP Policy Group'), [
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

	openRrmPlannerModal: function(allowDfs, container) {
		var self = this;
		var errEl = E('div', { 'class': 'alert-message warning', 'style': 'display:none;margin-bottom:10px;' });
		var bodyWrap = E('div', {}, [ E('p', { 'class': 'zmesh-sub' }, _('Computing interference-graph static channel assignment...')) ]);

		var cancelBtn = E('button', {
			'type': 'button',
			'class': 'btn cbi-button cbi-button-neutral',
			'click': ui.hideModal
		}, _('Close'));

		var applyBtn = E('button', {
			'type': 'button',
			'class': 'btn cbi-button cbi-button-positive',
			'disabled': true,
			'click': function() {
				errEl.style.display = 'none';
				cancelBtn.disabled = true;
				applyBtn.disabled = true;
				applyBtn.classList.add('spinning');
				api.acRrmPlan({ allow_dfs: !!allowDfs, apply: true }).then(function(res) {
					cancelBtn.disabled = false;
					applyBtn.disabled = false;
					applyBtn.classList.remove('spinning');
					if (!res || res.ok === false) {
						errEl.textContent = (res && res.error) ? String(res.error) : _('Failed to apply RRM channel plan.');
						errEl.style.display = '';
						return;
					}
					ui.hideModal();
					ui.addTimeLimitedNotification(null, E('p', {}, [
						_('RRM Lite channel plan dispatched (updated radios:') + ' ' + String(res.applied_count || 0) + ')'
					]), 3200, 'notice');
					self.reloadView(container);
				}).catch(function(err) {
					cancelBtn.disabled = false;
					applyBtn.disabled = false;
					applyBtn.classList.remove('spinning');
					errEl.textContent = api.safeErrorText(err, _('Operation failed. Please try again.'));
					errEl.style.display = '';
				});
			}
		}, _('Apply Channel Plan'));

		ui.showModal(_('RRM Lite Static Channel Plan Preview'), [
			E('div', { 'class': 'zmesh-modal' }, [
				errEl,
				E('div', { 'class': 'zmesh-sub', 'style': 'margin-bottom:10px;' },
					_('5G wireless-backhaul AP radios remain strictly locked on the upstream backhaul channel to prevent backhaul disconnection.')),
				bodyWrap,
				E('div', { 'class': 'button-row' }, [
					cancelBtn,
					applyBtn
				])
			])
		], 'cbi-modal');

		api.acRrmPlan({ allow_dfs: !!allowDfs, apply: false }).then(function(res) {
			if (!res || res.ok === false) {
				dom.content(bodyWrap, E('div', { 'class': 'zmesh-sub' }, [
					String((res && res.error) || _('zmeshd daemon is offline; start Mesh service to compute live RRM channel plan.'))
				]));
				return;
			}
			var items = Array.isArray(res.items) ? res.items : [];
			applyBtn.disabled = !(items.length > 0);
			dom.content(bodyWrap, E('div', { 'class': 'zmesh-ac-table-wrap' }, [
				E('table', { 'class': 'zmesh-ac-table' }, [
					E('thead', {}, [
						E('tr', {}, [
							E('th', {}, _('AP MAC')),
							E('th', {}, _('Band')),
							E('th', {}, _('Current CH')),
							E('th', {}, _('Planned CH')),
							E('th', {}, _('Constraint / Reason'))
						])
					]),
					E('tbody', {}, items.length ? items.map(function(it) {
						var changed = Number(it.old_chan) !== Number(it.new_chan);
						return E('tr', {}, [
							E('td', { 'style': 'font-family:var(--zmesh-mono);' }, [ String(it.al_mac || '-') ]),
							E('td', {}, [ rrmBandText(it.band, it.subband) ]),
							E('td', {}, [ String(it.old_chan || '-') ]),
							E('td', {}, [
								it.locked_backhaul ? api.pill('warn', 'CH ' + String(it.new_chan) + ' (' + _('Locked BH') + ')') :
								(changed ? api.pill('accent', 'CH ' + String(it.new_chan)) : api.pill('ok', 'CH ' + String(it.new_chan)))
							]),
							E('td', { 'class': 'zmesh-sub' }, [ String(it.reason || '-') ])
						]);
					}) : [
						E('tr', {}, [ E('td', { 'colspan': '5', 'class': 'zmesh-sub' }, _('No online AP radios reported yet.')) ])
					])
				])
			]));
		});
	},

	renderBody: function(ac, container) {
		var self = this;
		var d = ac || {};
		var groups = Array.isArray(d.uci_groups) ? d.uci_groups : [];
		var devs = Array.isArray(d.devices) ? d.devices : [];
		var profMap = {};
		(Array.isArray(d.uci_profiles) ? d.uci_profiles : []).forEach(function(p) {
			profMap[p.id] = p;
		});

		var rows = groups.map(function(g) {
			var memberCnt = devs.filter(function(dv) { return (dv.group_id || 'default') === g.id; }).length;
			var profBadges = (Array.isArray(g.profiles) ? g.profiles : []).map(function(pid) {
				var pr = profMap[pid];
				var label = pr ? (String(pr.ssid) + (Number(pr.vlan_id || 0) > 0 ? (' [V' + pr.vlan_id + ']') : '')) : String(pid);
				return api.pill('accent', label);
			});

			return E('tr', {}, [
				E('td', {}, [
					E('strong', {}, [ String(g.name || g.id) ]),
					E('div', { 'class': 'zmesh-sub' }, [ 'ID: ' + String(g.id) ])
				]),
				E('td', {}, [
					E('div', { 'style': 'display:flex;gap:4px;flex-wrap:wrap;' }, profBadges.length ? profBadges : [ api.pill('muted', _('None')) ])
				]),
				E('td', {}, [ String(memberCnt) + ' ' + _('APs') ]),
				E('td', {}, [
					g.balance_enable ?
						api.pill('ok', _('Soft BTM') + ' · ≤' + String(g.soft_max_sta || 32) + ' STA / ' + String(g.chan_util_limit || 75) + '%') :
						api.pill('muted', _('Disabled'))
				]),
				E('td', { 'style': 'white-space:nowrap;' }, [
					E('button', {
						'type': 'button',
						'class': 'zmesh-btn zmesh-btn-sm',
						'click': function() { self.openGroupModal(g, d, container); }
					}, _('Edit')),
					' ',
					g.id !== 'default' ? E('button', {
						'type': 'button',
						'class': 'zmesh-btn zmesh-btn-sm zmesh-btn-danger',
						'click': function() {
							api.confirmModal(
								_('Delete AP Group'),
								_('Delete AP policy group [') + String(g.name || g.id) + _(']? Member APs will automatically fall back to group “default”.'),
								_('Delete'),
								function() {
									return api.deleteAcGroup({ id: g.id }).then(function(res) {
										if (res && res.ok === false) {
											ui.addTimeLimitedNotification(null, E('p', {}, [ String(res.error || _('Delete failed')) ]), 4000, 'danger');
											return;
										}
										ui.addTimeLimitedNotification(null, E('p', {}, [ _('AP group deleted.') ]), 2800, 'notice');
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
						E('h3', { 'class': 'zmesh-title' }, _('AP Policy Groups & Soft Load Balancing')),
						E('div', { 'class': 'zmesh-sub' }, _('Organize floor or zone APs into policy groups with distinct multi-SSID VLAN sets and neighbor-guarded 802.11v soft load balancing.'))
					]),
					E('div', { 'style': 'display:flex;gap:8px;flex-wrap:wrap;' }, [
						E('button', {
							'type': 'button',
							'class': 'zmesh-btn zmesh-btn-sm',
							'click': function() { self.openRrmPlannerModal(false, container); }
						}, _('RRM Channel Plan (Non-DFS)')),
						E('button', {
							'type': 'button',
							'class': 'zmesh-btn zmesh-btn-sm',
							'click': function() { self.openRrmPlannerModal(true, container); }
						}, _('RRM Channel Plan (Allow DFS)')),
						E('button', {
							'type': 'button',
							'class': 'zmesh-btn zmesh-btn-sm zmesh-btn-primary',
							'click': function() { self.openGroupModal(null, d, container); }
						}, _('Add AP Group'))
					])
				]),
				E('div', { 'class': 'zmesh-ac-table-wrap' }, [
					E('table', { 'class': 'zmesh-ac-table' }, [
						E('thead', {}, [
							E('tr', {}, [
								E('th', {}, _('Group Name / ID')),
								E('th', {}, _('Bound Wireless Networks')),
								E('th', {}, _('Assigned APs')),
								E('th', {}, _('Soft Load Balancing')),
								E('th', {}, _('Actions'))
							])
						]),
						E('tbody', {}, rows)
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
