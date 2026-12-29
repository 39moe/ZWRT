'use strict';
'require baseclass';
'require uci';
'require fs';
'require ui';

/*
 * Change-audit / rollback / alert-history panel and its label helpers.
 * Methods are mixed into the zte-sqm view prototype by the main view.
 */


/* Localize fixed backend alert messages (sqm-npu-ctl status warnings). */
function l10nAlertMessage(msg) {
	var v = String(msg == null ? '' : msg);
	var m = /^硬件流控桶已使用 (\d+)\/(\d+)（≥80%），请清理临时限速或规划扩容$/.exec(v);
	if (m)
		return _('Hardware shaping buckets at %s/%s (≥80%); clear temporary limits or plan for expansion').format(m[1], m[2]);
	var known = {
		'NPU QoS 控制不可用，SQM 配置不会生效': 'NPU QoS control unavailable; SQM configuration will not take effect',
		'外部规则库 oaf.db 未安装，应用识别回退为端口/协议分类': 'External rule database oaf.db is not installed; app identification falls back to port/protocol classification'
	};
	return known[v] ? _(known[v]) : v;
}

var AUDIT_ACTION_META = {
	'apply':            { label: _('Save & Apply'),       cls: 'zsqm-tag-info' },
	'set-weights':      { label: _('Live Weight Tuning'),     cls: 'zsqm-tag-purple' },
	'history-rollback': { label: _('Rollback Config'),         cls: 'zsqm-tag-warn' },
	'flow-limit':       { label: _('Shaping Hardware Limits'),     cls: 'zsqm-tag-teal' },
	'host-limit':       { label: _('Device Hardware Limits'),     cls: 'zsqm-tag-teal' },
	'app-limit':        { label: _('App Hardware Limits'),     cls: 'zsqm-tag-teal' },
	'oaf-install':      { label: _('Install External Rule DB'),   cls: 'zsqm-tag-info' },
	'oaf-reload':       { label: _('Reload Rule DB'),       cls: 'zsqm-tag-info' },
	'whitelist-add':    { label: _('Add Whitelist Entry'),       cls: 'zsqm-tag-neutral' },
	'whitelist-del':    { label: _('Remove Whitelist Entry'),       cls: 'zsqm-tag-neutral' },
	'unlearn':          { label: _('Clear Learn Cache'),     cls: 'zsqm-tag-neutral' },
	'reset-stats':      { label: _('Reset Counters'),     cls: 'zsqm-tag-neutral' },
	'alerts-ack':       { label: _('Acknowledge Alert'),         cls: 'zsqm-tag-warn' },
	'mac-clear':        { label: _('Clear Client Stats'),     cls: 'zsqm-tag-neutral' },
	'hist-clear':       { label: _('Clear Behavior Archive'),     cls: 'zsqm-tag-neutral' }
};

var AUDIT_KEY_LABELS = {
	'wan.enabled': _('Enable SQM'),
	'wan.upload': _('Uplink Limit (kbit/s)'),
	'wan.download': _('Downlink Limit (kbit/s)'),
	'wan.profile': _('Priority Mode'),
	'wan.wan_ifname': _('WAN Interface'),
	'wan.wan_weights': _('Q0–Q7 DWRR Weights'),
	'wan.strict_mask': _('SP Strict-Priority Mask'),
	'wan.ds_bt_mode': _('Downlink BT Mode'),
	'wan.ds_bt_percent': _('Q7 BT Shared Cap (%)'),
	'wan.ds_bulk_percent': _('Q6 Bulk Shared Cap (%)'),
	'wan.autorate': _('Autorate'),
	'wan.autorate_reflectors': _('Delay Probe Target'),
	'wan.autorate_inc_ms': _('Delay Safe Ceiling (ms)'),
	'wan.autorate_dec_ms': _('Congestion Delay Floor (ms)'),
	'wan.autorate_min_pct': _('Min Rate Ratio (%)'),
	'wan.autorate_max_pct': _('Max Rate Ratio (%)'),
	'wan.ecn_ce_mark': _('L4S ECN Marking'),
	'wan.ecn_cir_pct': _('ECN CIR Threshold (%)'),
	'wan.dl_pipe_mode': _('Downlink Shaping Pipe'),
	'wan.q0_cap_percent': _('Q0 Safety Cap (%)'),
	'wan.wan_q_caps_pct': _('Per-Queue Uplink Caps (%)'),
	'wan.enable_oaf_db': _('Enable External oaf.db'),
	'wan.enable_custom_oaf': _('Enable Custom Rules'),
	'wan.enable_dns_sets': _('dnsmasq nftset Acceleration'),
	'wan.history_enabled': _('Client Behavior History'),
	'wan.history_flush_min': _('History Flush Interval (min)'),
	'wan.history_retain_days': _('History Retention (days)'),
	'wan.trust_dscp': _('LAN DSCP Trust Policy'),
	'wan.wash_dscp_up': _('Uplink DSCP Wash'),
	'wan.wash_dscp_down': _('Downlink DSCP Wash'),
	'wan.whitelist_ip': _('Whitelist IP/CIDR'),
	'wan.pcq_up_cir_kbps': _('Per-Client Uplink CIR'),
	'wan.pcq_up_pir_kbps': _('Per-Client Uplink PIR'),
	'wan.pcq_down_cir_kbps': _('Per-Client Downlink CIR'),
	'wan.pcq_down_pir_kbps': _('Per-Client Downlink PIR'),
	'wan.pon_secsch_enable': _('PON Stage-2 Scheduling'),
	'wan.pon_sp_qmask': _('PON SP Queue Mask'),
	'wan.pon_wrr_weights': _('PON WRR Weights')
};

function auditKeyLabel(key) {
	var k = String(key || '');
	if (Object.prototype.hasOwnProperty.call(AUDIT_KEY_LABELS, k))
		return AUDIT_KEY_LABELS[k];
	var m = /^([a-z]{2}_[^.]*)\.(.+)$/.exec(k);
	if (m) {
		var sub = m[2];
		var subMap = {
			'up_kbps': _('Uplink Limit (kbit/s)'),
			'down_kbps': _('Downlink Limit (kbit/s)'),
			'mac': 'MAC',
			'ip': 'IP',
			'app_id': _('App ID'),
			'cat_id': _('Category ID'),
			'name': _('Name'),
			'enabled': _('Enable'),
			'up': _('Uplink (kbit/s)'),
			'down': _('Downlink (kbit/s)')
		};
		return (m[1] + ' · ' + (subMap[sub] || sub));
	}
	return k;
}

function fmtAuditTime(tsSec) {
	var t = Number(tsSec);
	if (!isFinite(t) || t <= 0) return '-';
	var d = new Date(t * 1000);
	var pad = function(x) { return (x < 10 ? '0' : '') + x; };
	return pad(d.getMonth() + 1) + '-' + pad(d.getDate()) + ' ' +
		pad(d.getHours()) + ':' + pad(d.getMinutes()) + ':' + pad(d.getSeconds());
}

function auditValText(v) {
	var s = String(v == null ? '' : v);
	return s === '' ? _('(empty)') : s;
}

var methods = {
	confirmRollback: function(entry) {
		var self = this;
		if (!entry || !entry.id || !entry.snapshot)
			return;
		if (self.isReadOnly()) {
			ui.addNotification(null, E('p', {}, [_('This account is read-only and cannot roll back.')]), 'warning');
			return;
		}
		var meta = AUDIT_ACTION_META[entry.action] || { label: entry.action || _('Actions'), cls: 'zsqm-tag-neutral' };
		var changes = Array.isArray(entry.changes) ? entry.changes : [];
		var errEl = E('div', { 'class': 'zsqm-guide-err', 'role': 'alert' });
		var showErr = function(msg) {
			errEl.textContent = msg || '';
			errEl.style.display = msg ? 'block' : 'none';
		};
		var cancelBtn = E('button', {
			'type': 'button', 'class': 'btn cbi-button',
			'click': function() { ui.hideModal(); }
		}, _('Cancel'));
		var okBtn = E('button', {
			'type': 'button', 'class': 'btn cbi-button cbi-button-action',
			'click': function() {
				showErr('');
				okBtn.disabled = true;
				cancelBtn.disabled = true;
				okBtn.textContent = _('Rolling back…');
				return fs.exec('/usr/sbin/sqm-npu-ctl', self.withSession(['history-rollback', String(entry.id)])).then(function(res) {
					if (res && res.code !== 0)
						throw new Error((res.stderr || res.stdout || '').trim() || ('exit ' + res.code));
					ui.hideModal();
					ui.addTimeLimitedNotification(null, E('p', {},
						[_('Rolled back to the configuration before this operation and re-applied NPU hardware shaping.')]), 4000, 'notice');
					self.weightDraft = null;
					self.activePanel = 'audit';
					uci.unload('sqm-npu');
					return L.resolveDefault(uci.load('sqm-npu'), null).then(function() {
						self.syncAllFormFieldsFromUci();
					});
				}).then(function() {
					return self.fetchPanelData();
				}).catch(function(err) {
					okBtn.disabled = false;
					cancelBtn.disabled = false;
					okBtn.textContent = _('Confirm Rollback');
					showErr(_('Rollback failed:') + (err && err.message ? err.message : String(err)));
				});
			}
		}, _('Confirm Rollback'));

		ui.showModal(_('Confirm Config Rollback'), [
			E('div', { 'class': 'zsqm-modal-body' }, [
				E('div', { 'class': 'zsqm-guide-step' }, [
					E('div', { 'class': 'zsqm-audit-head' }, [
						E('span', { 'class': 'zsqm-tag ' + meta.cls }, meta.label),
						E('span', { 'class': 'zsqm-audit-time' }, fmtAuditTime(entry.ts))
					]),
					E('div', { 'class': 'zsqm-guide-note' },
						_('restores the full sqm-npu configuration before this operation (including') + ' ' + changes.length + ' ' + _('changes') +
						(entry.changes_truncated ? _(', diff list truncated') : '') + _(') and re-apply NPU hardware shaping immediately.'))
				]),
				E('div', { 'class': 'zsqm-guide-note' },
					_('The current configuration is saved as a new history entry; you can undo the rollback again from Change Audit.') +
					_('Rules persisted in UCI such as host/app limits are restored with the snapshot; hardware-only temporary limits are not part of the UCI snapshot.')),
				errEl
			]),
			E('div', { 'class': 'zsqm-modal-foot button-row right' }, [
				cancelBtn,
				E('button', {
					'type': 'button', 'class': 'btn cbi-button',
					'title': _('Close dialog and refresh audit records'),
					'click': function() {
						ui.hideModal();
						return self.fetchPanelData();
					}
				}, _('Refresh Records')),
				okBtn
			])
		], 'cbi-modal', 'zsqm-modal');
	},

	renderAuditPanel: function() {
		var self = this;
		var hist = self.lastHistory || {};
		var entries = Array.isArray(hist.entries) ? hist.entries : [];
		var capacity = Number(hist.capacity) || 60;
		var unavailable = hist.available === false;
		var ro = self.isReadOnly();
		var alertsData = self.lastAlerts || {};
		var alertEntries = Array.isArray(alertsData.entries) ? alertsData.entries : [];

		var alertRows = alertEntries.map(function(a) {
			var active = (a.active !== false);
			var acked = !!a.acked;
			var tags = [
				E('span', { 'class': 'zsqm-tag ' + (active ? 'zsqm-tag-warn' : 'zsqm-tag-ok') },
					active ? _('Active') : _('Resolved'))
			];
			if (acked)
				tags.push(E('span', { 'class': 'zsqm-tag zsqm-tag-ok' }, _('Acknowledged')));
			else if (active)
				tags.push(E('span', { 'class': 'zsqm-tag zsqm-tag-err' }, _('Unacknowledged')));
			var ackMeta = acked
				? (_('acknowledged at') + ' ' + fmtAuditTime(a.acked_ts) + (a.acked_by ? (' · ' + a.acked_by) : ''))
				: '';
			var metaText = _('first') + ' ' + fmtAuditTime(a.ts) + ' ' + _('· last') + ' ' + fmtAuditTime(a.last_ts) +
				(Number(a.count) > 1 ? (' ' + _('· cumulative') + ' ' + Number(a.count) + ' ' + _('times')) : '');
			if (a.resolved_ts)
				metaText += ' ' + _('· restore') + ' ' + fmtAuditTime(a.resolved_ts);
			if (ackMeta)
				metaText += ' · ' + ackMeta;
			return E('div', { 'class': 'zsqm-alert-history-row' + (active ? ' is-active' : '') }, [
				E('div', { 'class': 'zsqm-alert-history-main' }, [
					E('div', { 'class': 'zsqm-audit-head' }, tags),
					E('div', { 'class': 'zsqm-alert-history-msg' }, [ l10nAlertMessage(a.message) ]),
					E('div', { 'class': 'zsqm-alert-history-meta' }, metaText)
				]),
				(!ro && !acked) ? E('button', {
					'type': 'button', 'class': 'cbi-button',
					'title': _('Acknowledge this alert and record the operator'),
					'click': function() {
						return self.runCtlAndRefresh(['alerts-ack', String(a.id)],
							_('Alert acknowledged:') + String(a.message || ''));
					}
				}, _('Acknowledge Alert')) : (ro && !acked ? E('span', { 'class': 'zsqm-muted' }, _('Read-only')) : '')
			]);
		});

		var alertCard = E('div', { 'class': 'zsqm-card', 'style': 'margin-bottom:14px;' }, [
			E('div', { 'class': 'zsqm-sec-hd' }, [
				E('div', {}, [
					E('div', { 'class': 'zsqm-sec-title' }, _('Alert History & Ack')),
					E('div', { 'class': 'zsqm-muted' },
						_('Automatically records NPU unavailable, missing external rule database, shaping buckets ≥80% and more, persisting ack state;') +
						_('currently active') + ' ' + (Number(alertsData.active) || 0) + ' ' + _('entries, pending acknowledgement') + ' ' + (Number(alertsData.unacked) || 0) + ' ' + _('entries.'))
				]),
				E('div', { 'class': 'zsqm-btn-row' }, [
					(Number(alertsData.unacked) > 0 && !ro) ? E('button', {
						'type': 'button', 'class': 'cbi-button cbi-button-action',
						'title': _('Acknowledge All'),
						'click': function() {
							return self.runCtlAndRefresh(['alerts-ack', 'all'], _('All alerts acknowledged.'));
						}
					}, _('Ack All')) : '',
					E('button', {
						'type': 'button', 'class': 'cbi-button',
						'title': _('Re-read alert records'),
						'click': function() { return self.fetchPanelData(false); }
					}, _('Refresh Alerts'))
				])
			]),
			alertsData.available === false
				? E('div', { 'class': 'zsqm-guide-err', 'style': 'display:block;', 'role': 'alert' },
					_('Cannot read alert history: the read command failed, or this account lacks read permission.'))
				: (alertRows.length
					? E('div', { 'class': 'zsqm-audit-list' }, alertRows)
					: E('div', { 'class': 'zsqm-muted' }, _('No alert records.')))
		]);

		var header = E('div', { 'class': 'zsqm-card', 'style': 'margin-bottom:14px;' }, [
			E('div', { 'class': 'zsqm-sec-hd' }, [
				E('div', {}, [
					E('div', { 'class': 'zsqm-sec-title' }, _('Operation Audit & Config History')),
					E('div', { 'class': 'zsqm-muted' },
						_('Records save/apply, weight tuning, hardware rate limits and rule base operations, keeping the most recent %s entries; entries with a snapshot can be restored to the full configuration before that operation (including weights and up/down/host/application rate limits).').format(String(capacity)))
				]),
				E('div', { 'class': 'zsqm-btn-row' }, [
					E('button', {
						'type': 'button', 'class': 'cbi-button',
						'title': _('Re-read change history'),
						'click': function() { return self.fetchPanelData(false); }
					}, _('Refresh Records'))
				])
			])
		]);

		if (unavailable) {
			return E('div', {}, [
				header,
				alertCard,
				E('div', { 'class': 'zsqm-card' }, [
					E('div', { 'class': 'zsqm-guide-err', 'style': 'display:block;', 'role': 'alert' },
						_('Cannot read the change history: the read command failed, or this account lacks read permission.')),
					E('div', { 'class': 'zsqm-btn-row', 'style': 'margin-top:10px;' }, [
						E('button', {
							'type': 'button', 'class': 'cbi-button cbi-button-action',
							'click': function() { return self.fetchPanelData(false); }
						}, _('Retry'))
					])
				])
			]);
		}

		if (!entries.length) {
			return E('div', {}, [
				header,
				alertCard,
				E('div', { 'class': 'zsqm-card' }, [
					E('div', { 'class': 'zsqm-sec-title', 'style': 'margin-bottom:6px;' }, _('No change records')),
					E('div', { 'class': 'zsqm-muted' },
						_('Save & Apply in Settings, tune weights in Flow Overview, or apply host/app/flow limits;') +
						_('audit entries with config diffs and timestamps will appear here and can be rolled back in one click.'))
				])
			]);
		}

		var rows = entries.map(function(e) {
			var meta = AUDIT_ACTION_META[e.action] || { label: e.action || _('Actions'), cls: 'zsqm-tag-neutral' };
			var changes = Array.isArray(e.changes) ? e.changes : [];
			var isRollback = (e.action === 'history-rollback');
			var detailText = String(e.detail || '').trim();
			var failed = (e.ok === false);

			var changeNodes = changes.map(function(c) {
				var before = String(c.before == null ? '' : c.before);
				var after = String(c.after == null ? '' : c.after);
				return E('div', { 'class': 'zsqm-audit-change' }, [
					E('span', { 'class': 'zsqm-audit-k', 'title': String(c.key || '') }, auditKeyLabel(c.key)),
					before !== '' ? E('span', { 'class': 'zsqm-audit-v zsqm-audit-old', 'title': before }, before) : '',
					E('span', { 'class': 'zsqm-muted' }, '→'),
					E('span', { 'class': 'zsqm-audit-v zsqm-audit-new', 'title': after }, auditValText(after))
				]);
			});

			var changeArea;
			if (changeNodes.length) {
				var changeChildren = changeNodes.slice();
				if (e.changes_truncated || changes.length > 6)
					changeChildren.push(E('div', { 'class': 'zsqm-muted' },
						_('total') + ' ' + changes.length + ' ' + _('differences') + (e.changes_truncated ? _('(first 60 shown)') : '')));
				changeArea = E('div', { 'class': 'zsqm-audit-changes' }, changeChildren);
			} else {
				changeArea = E('div', { 'class': 'zsqm-muted' },
					e.snapshot ? _('No configuration differences') : _('Runtime operation, no UCI config difference'));
			}

			var actionNode;
			if (e.snapshot && !ro) {
				actionNode = E('button', {
					'type': 'button', 'class': 'cbi-button',
					'title': _('Restore the full configuration before this operation and re-apply NPU hardware shaping'),
					'click': function() { self.confirmRollback(e); }
				}, _('Roll Back to Previous Config'));
			} else if (e.snapshot) {
				actionNode = E('span', { 'class': 'zsqm-muted', 'title': _('Read-only, cannot roll back') }, _('Read-only'));
			} else {
				actionNode = E('span', { 'class': 'zsqm-muted' }, _('Not rollback-able'));
			}

			var headChildren = [
				E('span', { 'class': 'zsqm-tag ' + meta.cls }, meta.label)
			];
			if (failed)
				headChildren.push(E('span', { 'class': 'zsqm-tag zsqm-tag-err' }, _('Failed')));
			headChildren.push(E('span', { 'class': 'zsqm-audit-time' }, fmtAuditTime(e.ts)));

			var leftChildren = [
				E('div', { 'class': 'zsqm-audit-head' }, headChildren)
			];
			if (detailText)
				leftChildren.push(E('div', { 'class': 'zsqm-audit-detail', 'title': detailText },
					[ (e.action === 'history-rollback' ? _('Target entry #') : _('Parameters:')) + detailText ]));
			leftChildren.push(E('div', { 'class': 'zsqm-audit-detail' },
				[ _('Operator:') + String(e.actor || _('Unattributed')) + ' ' + _('· entry #') + String(e.id || '-') ]));

			return E('div', { 'class': 'zsqm-audit-row' + (isRollback ? ' is-rollback' : '') }, [
				E('div', {}, leftChildren),
				changeArea,
				E('div', { 'class': 'zsqm-audit-actions' }, [actionNode])
			]);
		});

		return E('div', {}, [header, alertCard, E('div', { 'class': 'zsqm-audit-list' }, rows)]);
	},

	renderGlossaryCard: function() {
		var items = [
			['DWRR', _('Deficit Weighted Round Robin shares transmission opportunities across 8 queues by weight; without a queue split, even 4096 B round-robin is used.')],
			[_('Q0–Q7 Queue Split'), _('Activates only with > 0 external OAF rules and smart priority mode; rule databases/content are not bundled with the firmware.')],
			['OAF / oaf.db', _('External ZOAF rule database (not built in); you can also write custom_oaf.cfg in App Rules.')],
			['L4S / ECN', _('Low-latency, low-loss queuing; in the PLCR Yellow range, ECN-capable packets get hardware CE marking to reduce queueing delay and retransmits.')],
			['H-QoS / CIR / PIR', _('Hierarchical QoS: CIR is the committed rate, PIR the peak cap; PLCR 4K/4095 are hardware token buckets.')],
			['Autorate', _('Scales UL/DL limits from RTT deltas and queue depth; sleeps when idle.')],
			[_('Shaping Bucket Capacity'), _('Hardware shaping bucket cap is about 1024; ≥80% triggers a status alert and is logged; clear stale temporary limits or plan for expansion.')],
		];
		return E('details', { 'class': 'zsqm-glossary' }, [
			E('summary', {}, _('Glossary & Definitions (DWRR / L4S / H-QoS / CIR / PIR / PLCR / OAF)')),
			E('div', { 'class': 'zsqm-glossary-grid' }, items.map(function(it) {
				return E('div', { 'class': 'zsqm-glossary-item' }, [
					E('strong', {}, it[0] + _('：')), it[1]
				]);
			}))
		]);
	},
};

return baseclass.extend({ methods: methods });
