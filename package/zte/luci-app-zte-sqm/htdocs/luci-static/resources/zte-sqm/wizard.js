'use strict';
'require baseclass';
'require uci';
'require fs';
'require ui';
'require zte-sqm.common as common';

/*
 * First-run setup wizard and persistent action feedback.
 * These methods are mixed into the zte-sqm view prototype by the main
 * view; `this` always refers to the live view instance.
 */

var describeOafDb = common.describeOafDb;
var fmtKbps = common.fmtKbps;
var iconSvg = common.iconSvg;
var fmtClock = common.fmtClock;

var methods = {
	renderGuideCallout: function() {
		var self = this;
		if (self.guideDismissed) return '';
		var st = self.lastStatus || {};
		var cfg = st.config || {};
		var hwActive = (st.experimental_sqm === 'Y');
		var enabled = hwActive || !!cfg.enabled;
		var totalOaf = (Number(cfg.domain_rules) || 0) + (Number(cfg.sig_rules) || 0);
		var profile = String(cfg.profile || uci.get('sqm-npu', 'wan', 'profile') || 'smart');
		if (enabled && (totalOaf > 0 || profile === 'balanced')) return '';
		var dbInfo = describeOafDb(cfg);
		var title, desc;
		if (!enabled) {
			title = _('SQM not enabled · 3 steps to get started');
			desc = _('Enter your ISP plan bandwidth, pick a priority mode and enable. Current rule database:') + dbInfo.shortText + _(', OAF rules') + ' ' + totalOaf + ' ' + _('entries.') +
				_('Without rules, SQM still shapes aggregate bandwidth and host/app limits, but Q0–Q7 stay even.');
		} else if (!hwActive) {
			title = _('Enabled setting saved, not yet applied to NPU hardware');
			desc = _('UCI currently has enabled=1 (download') + ' ' + fmtKbps(cfg.download || 0) + ' ' + _('· upload') + ' ' + fmtKbps(cfg.upload || 0) +
				_('), but hardware shaping is not active. Open the Setup Guide to confirm and apply, or click "Save & Apply" on the Settings tab.');
		} else {
			title = _('SQM is enabled, but Q0–Q7 queues are not split yet');
			desc = _('current OAF rules:') + ' ' + totalOaf + ' ' + _('rules; Q0-Q7 stay evenly weighted at 4096 B, so only total bandwidth shaping and host/application rate limits apply.') +
				_('To split queues, prepare and load your own rules (this plugin ships no rule database or rule content).');
		}
		return E('div', { 'class': 'zsqm-guide' + (!enabled ? '' : ' is-warn'), 'role': 'region', 'aria-label': _('SQM Setup Guide') }, [
			E('div', { 'class': 'zsqm-guide-main' }, [
				E('div', { 'class': 'zsqm-guide-title' }, title),
				E('div', { 'class': 'zsqm-guide-desc' }, desc)
			]),
			E('div', { 'class': 'zsqm-btn-row' }, [
				E('button', {
					'type': 'button', 'class': 'cbi-button cbi-button-action',
					'click': function() { self.openSetupGuide(); }
				}, _('Open Setup Guide')),
				E('button', {
					'type': 'button', 'class': 'cbi-button',
					'title': _('Open App Rules to view rule database status and help'),
					'click': function() {
						self.guideDismissed = true;
						self.activePanel = 'rules';
						self.ensureCustomOafLoaded();
						self.refreshActiveView();
					}
				}, _('App Rules')),
				E('button', {
					'type': 'button', 'class': 'cbi-button',
					'title': _('Hide this hint for now (shown again after refresh)'),
					'click': function() { self.guideDismissed = true; self.refreshActiveView(); }
				}, _('Later'))
			])
		]);
	},

	openSetupGuide: function() {
		var self = this;
		var st = self.lastStatus || {};
		var cfg = st.config || {};
		var dbInfo = describeOafDb(cfg);
		var totalOaf = (Number(cfg.domain_rules) || 0) + (Number(cfg.sig_rules) || 0);
		var curUp = Number(uci.get('sqm-npu', 'wan', 'upload')) || 0;
		var curDown = Number(uci.get('sqm-npu', 'wan', 'download')) || 0;
		var curProfile = String(uci.get('sqm-npu', 'wan', 'profile') || 'smart') === 'balanced' ? 'balanced' : 'smart';
		var wanText = (cfg.wan_dev && cfg.wan_dev !== 'auto')
			? (cfg.wan_dev + (cfg.wan_phys && cfg.wan_dev !== cfg.wan_phys ? (_('（') + cfg.wan_phys + _('）')) : ''))
			: (_('Auto-detect') + (cfg.wan_phys ? (' ' + _('(current') + ' ' + cfg.wan_phys + _('）')) : ''));

		var parseLimit = function(raw) {
			var v = String(raw == null ? '' : raw).trim();
			if (!/^\d+$/.test(v)) return null;
			var n = Number(v);
			return (isFinite(n) && n >= 0 && n <= 2500000) ? n : null;
		};
		var parseSigned = function(raw) {
			var v = String(raw == null ? '' : raw).trim();
			if (!/^\d+(\.\d+)?$/.test(v)) return null;
			var n = Number(v);
			return (isFinite(n) && n > 0 && n <= 10000) ? n : null;
		};

		var signedDownIn = E('input', {
			'type': 'number', 'min': '0', 'step': '1', 'class': 'cbi-input-text',
			'placeholder': _('e.g. 1000'), 'aria-label': _('Plan Downlink Bandwidth (Mbps)'),
			'autocomplete': 'off', 'inputmode': 'decimal'
		});
		var signedUpIn = E('input', {
			'type': 'number', 'min': '0', 'step': '1', 'class': 'cbi-input-text',
			'placeholder': _('e.g. 100'), 'aria-label': _('Plan Uplink Bandwidth (Mbps)'),
			'autocomplete': 'off', 'inputmode': 'decimal'
		});
		var downIn = E('input', {
			'type': 'number', 'min': '0', 'max': '2500000', 'step': '1', 'class': 'cbi-input-text',
			'aria-label': _('Downlink Limit (kbit/s)'), 'autocomplete': 'off',
			'value': curDown > 0 ? String(curDown) : ''
		});
		var upIn = E('input', {
			'type': 'number', 'min': '0', 'max': '2500000', 'step': '1', 'class': 'cbi-input-text',
			'aria-label': _('Uplink Limit (kbit/s)'), 'autocomplete': 'off',
			'value': curUp > 0 ? String(curUp) : ''
		});
		var profileSel = E('select', { 'class': 'cbi-input-select', 'aria-label': _('Traffic Priority Mode') }, [
			E('option', { 'value': 'smart', 'selected': curProfile === 'smart' ? 'selected' : null },
				_('Smart Queue Priority (recommended: schedule Q0–Q7 after OAF rules load)')),
			E('option', { 'value': 'balanced', 'selected': curProfile === 'balanced' ? 'selected' : null },
				_('Balanced Pass-Through (keep rules, force even 8-queue 4096 B)'))
		]);
		var summary = E('div', { 'class': 'zsqm-guide-summary', 'aria-live': 'polite' });
		var errEl = E('div', { 'class': 'zsqm-guide-err', 'role': 'alert' });

		var showErr = function(msg) {
			errEl.textContent = msg || '';
			/* The stylesheet defaults this block to display:none; an empty
			 * inline value would fall back to that rule. */
			errEl.style.display = msg ? 'block' : 'none';
		};
		var refreshSummary = function() {
			var down = parseLimit(downIn.value), up = parseLimit(upIn.value);
			var parts = [];
			if (down == null || up == null) {
				parts.push(_('Limit must be an integer 0–2500000 (kbit/s); 0 = unlimited.'));
			} else {
				parts.push(_('Will write and enable:') + (down > 0 ? (_('download') + ' ' + fmtKbps(down) + _('（') + down + ' kbit/s）') : _('Downlink unlimited')) +
					' · ' + (up > 0 ? (_('upload') + ' ' + fmtKbps(up) + _('（') + up + ' kbit/s）') : _('Uplink unlimited')));
				if (down > 0 && down < 1000)
					parts.push(_('Downlink is below 1 Mbps; please confirm the value.'));
				if (up > 0 && up < 500)
					parts.push(_('Uplink is below 0.5 Mbps; please confirm the value.'));
			}
			summary.textContent = parts.join(' ');
		};
		downIn.addEventListener('input', function() { showErr(''); refreshSummary(); });
		upIn.addEventListener('input', function() { showErr(''); refreshSummary(); });

		var fillFromSigned = function() {
			var sd = parseSigned(signedDownIn.value), su = parseSigned(signedUpIn.value);
			if (sd == null && su == null) {
				showErr(_('Enter at least one plan bandwidth (Mbps, > 0) before calculating.'));
				return false;
			}
			showErr('');
			if (sd != null) downIn.value = String(Math.max(1, Math.round(sd * 1000 * 0.94)));
			if (su != null) upIn.value = String(Math.max(1, Math.round(su * 1000 * 0.92)));
			refreshSummary();
			return true;
		};

		refreshSummary();

		var rulesNote = totalOaf > 0
			? (_('loaded') + ' ' + totalOaf + ' ' + _('OAF rules; smart priority mode schedules traffic by Q0-Q7 weights.'))
			: (_('No rules available: Q0–Q7 stay even, only aggregate shaping and host/app limits apply. To respect software copyright, this plugin ships no rule database or rule content;') +
				_('to schedule by app/category, prepare your own rules and import them in App Rules.'));

		var body = E('div', { 'class': 'zsqm-modal-body' }, [
			E('div', { 'class': 'zsqm-guide-steps' }, [
				E('div', { 'class': 'zsqm-guide-step' }, [
					E('div', { 'class': 'zsqm-guide-step-h' }, _('1) Bandwidth & Limits (WAN:') + wanText + _('）')),
					E('div', { 'class': 'zsqm-guide-note' },
						_('Enter your ISP plan bandwidth (Mbps) and click "Calculate 94% / 92%" to fill recommended limits, or enter limits directly (kbit/s).')),
					E('div', { 'class': 'zsqm-guide-calc' }, [
						E('label', { 'class': 'zsqm-field' }, [
							E('span', {}, _('Plan Downlink (Mbps)')), signedDownIn
						]),
						E('label', { 'class': 'zsqm-field' }, [
							E('span', {}, _('Plan Uplink (Mbps)')), signedUpIn
						]),
						E('button', {
							'type': 'button', 'class': 'cbi-button cbi-button-action',
							'title': _('Calculate 94% of plan downlink and 92% of plan uplink and fill the fields below'),
							'click': fillFromSigned
						}, _('Calculate 94% / 92% & Fill'))
					]),
					E('div', { 'class': 'zsqm-form-grid-2' }, [
						E('label', { 'class': 'zsqm-field' }, [
							E('span', {}, _('Downlink Limit (kbit/s)')), downIn
						]),
						E('label', { 'class': 'zsqm-field' }, [
							E('span', {}, _('Uplink Limit (kbit/s)')), upIn
						])
					]),
					summary
				]),
				E('div', { 'class': 'zsqm-guide-step' }, [
					E('div', { 'class': 'zsqm-guide-step-h' }, _('2) Traffic Priority Mode')),
					profileSel,
					E('div', { 'class': 'zsqm-guide-note' },
						_('Smart priority: schedule Q0–Q7 by weight after OAF rules load (even queues without rules); balanced pass-through: keep rules but force even 4096 B.'))
				]),
				E('div', { 'class': 'zsqm-guide-step' }, [
					E('div', { 'class': 'zsqm-guide-step-h' }, _('3) Rule Database & Queue State')),
					E('div', { 'class': 'zsqm-btn-row' }, [
						E('span', { 'class': 'zsqm-tag ' + (dbInfo.tagCls || 'zsqm-tag-neutral') }, dbInfo.tagText || _('Not installed')),
						E('span', { 'class': 'zsqm-guide-note' }, dbInfo.shortText + ' ' + _('· OAF rules') + ' ' + totalOaf + ' ' + _('entries'))
					]),
					E('div', { 'class': 'zsqm-guide-note' }, rulesNote)
				])
			]),
			errEl
		]);

		var applyBtn = E('button', {
			'type': 'button', 'class': 'btn cbi-button cbi-button-action',
			'click': function() {
				var down = parseLimit(downIn.value), up = parseLimit(upIn.value);
				if ((down == null || up == null) &&
				    (parseSigned(signedDownIn.value) != null || parseSigned(signedUpIn.value) != null)) {
					fillFromSigned();
					down = parseLimit(downIn.value);
					up = parseLimit(upIn.value);
				}
				if (down == null || up == null) {
					showErr(_('Invalid limit: enter an integer 0–2500000 (kbit/s), or enter plan bandwidth and auto-calculate.'));
					return;
				}
				if (down === 0 && up === 0) {
					showErr(_('SQM does not shape when both limits are 0. Enter at least one value > 0; to schedule by rules only, close the guide and enable it manually in Settings.'));
					return;
				}
				showErr('');
				applyBtn.disabled = true;
				applyBtn.textContent = _('Applying…');
				var profile = profileSel.value === 'balanced' ? 'balanced' : 'smart';
				uci.set('sqm-npu', 'wan', 'enabled', '1');
				uci.set('sqm-npu', 'wan', 'upload', String(up));
				uci.set('sqm-npu', 'wan', 'download', String(down));
				uci.set('sqm-npu', 'wan', 'profile', profile);
				/* Keep the configuration form in sync so a later manual save
				 * writes the same values the wizard applied. */
				self.syncFormMapField('enabled', '1', true, true);
				self.syncFormMapField('upload', String(up), false, true);
				self.syncFormMapField('download', String(down), false, true);
				self.syncFormMapField('profile', profile, false, true);
				return self.commitSqmUci().then(function() {
					return fs.exec('/usr/sbin/sqm-npu-ctl', self.withSession(['apply']));
				}).then(function(res) {
					if (res && res.code !== 0)
						throw new Error((res.stderr || res.stdout || '').trim() || ('exit ' + res.code));
					ui.hideModal();
					var msg = _('quick setup applied: SQM enabled, download') + ' ' + (down > 0 ? fmtKbps(down) : _('Unlimited')) +
						' ' + _('/ upload') + ' ' + (up > 0 ? fmtKbps(up) : _('Unlimited')) + _(', priority mode:') +
						(profile === 'balanced' ? _('Balanced pass-through') : _('Smart priority')) + _('。');
					if (profile !== 'balanced' && totalOaf === 0)
						msg += ' ' + _('With 0 OAF rules Q0-Q7 stay evenly weighted; only bandwidth shaping and rate limits apply.');
					ui.addTimeLimitedNotification(null, E('p', {}, [msg]), 8000, 'notice');
					self.activePanel = 'overview';
					self.guideDismissed = false;
					return self.fetchPanelData();
				}).catch(function(err) {
					applyBtn.disabled = false;
					applyBtn.textContent = _('Save & Apply');
					showErr(_('Apply failed:') + (err && err.message ? err.message : String(err)));
				});
			}
		}, _('Save & Apply'));
		if (self.isReadOnly()) {
			applyBtn.disabled = true;
			applyBtn.title = _('This account is read-only and cannot save configuration');
			applyBtn.textContent = _('Read-only (cannot apply)');
		}

		ui.showModal(_('First-Time Setup Guide'), [
			body,
			E('div', { 'class': 'zsqm-modal-foot button-row right' }, [
				E('button', {
					'type': 'button', 'class': 'btn cbi-button',
					'click': function() { ui.hideModal(); }
				}, _('Cancel')),
				E('button', {
					'type': 'button', 'class': 'btn cbi-button',
					'title': _('Close guide and open App Rules to view rule databases and custom rules'),
					'click': function() {
						ui.hideModal();
						self.activePanel = 'rules';
						self.ensureCustomOafLoaded();
						self.refreshActiveView();
					}
				}, _('Open App Rules')),
				applyBtn
			])
		], 'cbi-modal', 'zsqm-modal', 'zsqm-modal-wide');
	},

	syncAllFormFieldsFromUci: function() {
		if (typeof document === 'undefined')
			return;
		var nodes = document.querySelectorAll('[name^="cbid.sqm-npu.wan."], [id^="widget.cbid.sqm-npu.wan."]');
		for (var i = 0; i < nodes.length; i++) {
			var el = nodes[i];
			var tag = el.tagName;
			if (tag !== 'INPUT' && tag !== 'SELECT' && tag !== 'TEXTAREA')
				continue;
			if (el.type === 'hidden' || el.type === 'file')
				continue;
			var key = '';
			var nm = el.getAttribute('name');
			if (nm && nm.indexOf('cbid.sqm-npu.wan.') === 0)
				key = nm.slice('cbid.sqm-npu.wan.'.length);
			else {
				var id = el.getAttribute('id') || '';
				if (id.indexOf('widget.cbid.sqm-npu.wan.') === 0)
					key = id.slice('widget.cbid.sqm-npu.wan.'.length);
			}
			if (!key || key.indexOf('.') >= 0)
				continue;
			var val = uci.get('sqm-npu', 'wan', key);
			if (val == null)
				continue;
			if (el.type === 'checkbox')
				el.checked = (String(val) === '1' || val === true);
			else
				el.value = String(val);
		}
	},

	/*
	 * Persistent action feedback: survives the 3 s poll redraw so an
	 * operator can still read what the last mutation reported.
	 */
	setFeedback: function(level, title, detail) {
		this.lastFeedback = {
			level: level || 'info',
			title: String(title == null ? '' : title),
			detail: String(detail == null ? '' : detail),
			ts: Date.now()
		};
	},

	describeCtlAction: function(args) {
		var cmd = (args && args[0]) ? String(args[0]) : '';
		var sub = (args && args[1]) ? String(args[1]) : '';
		var map = {
			'set-weights': _('Apply Queue Weights'),
			'flow-limit': (sub === 'clear' ? _('Clear Per-Flow Limits') : _('Update Per-Flow Limit')),
			'host-limit': (sub === 'clear' || sub === 'del' ? _('Remove Device Limit') : _('Update Device Limit')),
			'app-limit': (sub === 'clear' || sub === 'del' ? _('Remove App Limit') : _('Update App Limit')),
			'whitelist-add': _('Add Whitelist'),
			'whitelist-del': _('Remove Whitelist Entry'),
			'reset-stats': _('Reset Counters'),
			'hist-flush': _('Archive Behavior History'),
			'hist-clear': _('Clean Behavior History'),
			'mac-clear': _('Clear Client Records'),
			'sync-mac-policy': _('Sync Client Policies'),
			'apply': _('Apply NPU Shaping Config'),
			'start': _('Start NPU Shaping'),
			'stop': _('Stop NPU Shaping'),
			'oaf-reload': _('Reload Rule DB'),
			'oaf-install': _('Install External Rule DB'),
			'unlearn': _('Clear Learn Cache'),
			'history-rollback': _('Rollback Config'),
			'alerts-ack': _('Acknowledge Alert')
		};
		return map[cmd] || (_('run') + ' ' + cmd);
	},

	renderFeedbackBar: function() {
		var self = this;
		var fb = this.lastFeedback;
		if (!fb) return '';
		var clsMap = { ok: 'is-ok', warn: 'is-warn', danger: 'is-err', info: '' };
		var iconMap = { ok: 'check', warn: 'alert', danger: 'close', info: 'info' };
		var cls = clsMap[fb.level] == null ? '' : clsMap[fb.level];
		var glyph = iconSvg(iconMap[fb.level] || 'info', 16);
		return E('div', {
			'class': ('zsqm-feedback ' + cls).trim(),
			'role': 'status',
			'data-feedback-level': fb.level
		}, [
			E('span', { 'class': 'zsqm-feedback-glyph', 'aria-hidden': 'true' }, [ glyph ]),
			E('div', { 'class': 'zsqm-feedback-body' }, [
				E('div', { 'class': 'zsqm-feedback-title' }, fb.title),
				fb.detail ? E('div', { 'class': 'zsqm-feedback-detail' }, fb.detail) : null
			].filter(function(x) { return x != null; })),
			fb.ts ? E('span', { 'class': 'zsqm-feedback-ts' }, fmtClock(fb.ts)) : null,
			E('button', {
				'type': 'button',
				'class': 'zsqm-feedback-close',
				'title': _('Dismiss'),
				'aria-label': _('Dismiss'),
				'click': function() {
					self.lastFeedback = null;
					self.refreshActiveView(true);
				}
			}, [ iconSvg('close', 14) ])
		].filter(function(x) { return x != null; }));
	},

	/*
	 * A failed poll keeps the last good snapshot on screen; say so
	 * explicitly instead of letting stale numbers look live.
	 */
	renderStaleBar: function() {
		var self = this;
		if (!this.pollError || this.pollPaused) return '';
		return E('div', { 'class': 'zsqm-feedback is-warn', 'role': 'alert' }, [
			E('span', { 'class': 'zsqm-feedback-glyph', 'aria-hidden': 'true' }, [ iconSvg('alert', 16) ]),
			E('div', { 'class': 'zsqm-feedback-body' }, [
				E('div', { 'class': 'zsqm-feedback-title' }, _('Status refresh failed; showing the last successfully read data')),
				E('div', { 'class': 'zsqm-feedback-detail' }, this.pollError)
			]),
			E('button', {
				'type': 'button',
				'class': 'cbi-button zsqm-btn-sm zsqm-feedback-action',
				'click': function() { self.fetchPanelData(false); }
			}, _('Retry Now'))
		]);
	},
};

return baseclass.extend({ methods: methods });
