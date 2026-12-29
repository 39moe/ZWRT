'use strict';
'require baseclass';
'require uci';
'require ui';
'require zte-sqm.common as common';

/*
 * Exercise (drill) capture / compare / replay panel.
 * Snapshots live in browser localStorage only; the device configuration
 * is never changed by a capture.
 */

var fmtBytes = common.fmtBytes;
var fmtKbps = common.fmtKbps;
var fmtLiveRateKbps = common.fmtLiveRateKbps;
var WEIGHT_PRESETS = common.WEIGHT_PRESETS;
var QUEUE_META = common.QUEUE_META;
var matchWeightPreset = common.matchWeightPreset;
var localTodayYmd = common.localTodayYmd;
var fmtClock = common.fmtClock;
var fmtDateTimeShort = common.fmtDateTimeShort;

/*
 * Drill (exercise) snapshots: capture the live state a few times while
 * different traffic scenarios run, then compare the captures side by
 * side and replay a captured weight set.  Records stay in the browser
 * (localStorage) and can be exported/imported as JSON so an exercise
 * can be reproduced on another workstation.  Capturing never touches
 * the device configuration.
 */
var DRILL_STORAGE_KEY = 'zte-sqm-drill-snapshots-v1';
var DRILL_MAX_SNAPS = 12;
var DRILL_COMPARE_MAX = 3;
var DRILL_SCENES = [
	{ id: 'baseline', label: _('Daily Light Baseline'), tag: 'zsqm-tag-neutral', hint: _('Normal web/office traffic as a reference baseline') },
	{ id: 'gaming', label: _('Gaming Low Latency'), tag: 'zsqm-tag-info', hint: _('Small real-time packets; watch RTT and Q0/Q1 weights') },
	{ id: 'download', label: _('Large File Download'), tag: 'zsqm-tag-purple', hint: _('Sustained bulk flow; check whether Q6/Q7 are throttled') },
	{ id: 'stress', label: _('Heavy Load Congestion'), tag: 'zsqm-tag-warn', hint: _('Near link capacity; observe queueing, loss and Autorate') },
	{ id: 'custom', label: _('Custom Scenario'), tag: 'zsqm-tag-teal', hint: _('Describe the actual drill') }
];

function drillSceneMeta(id) {
	for (var i = 0; i < DRILL_SCENES.length; i++)
		if (DRILL_SCENES[i].id === id) return DRILL_SCENES[i];
	return DRILL_SCENES[0];
}

function drillSceneLabel(id) {
	return drillSceneMeta(id).label;
}

function drillLoadSnaps() {
	try {
		if (typeof localStorage === 'undefined') return [];
		var raw = localStorage.getItem(DRILL_STORAGE_KEY);
		if (!raw) return [];
		var arr = JSON.parse(raw);
		if (!Array.isArray(arr)) return [];
		return arr.filter(function(s) {
			return s && typeof s === 'object' && s.id && s.ts && s.data && typeof s.data === 'object';
		}).slice(-DRILL_MAX_SNAPS);
	} catch (e) {
		return [];
	}
}

function drillSaveSnaps(snaps) {
	try {
		if (typeof localStorage === 'undefined') return false;
		localStorage.setItem(DRILL_STORAGE_KEY, JSON.stringify(snaps || []));
		return true;
	} catch (e) {
		return false;
	}
}

function drillNormalizeWeights(raw) {
	var out = [];
	var arr = Array.isArray(raw) ? raw : String(raw == null ? '' : raw).trim().split(/[\s,]+/);
	for (var i = 0; i < 8; i++) {
		var n = parseInt(arr[i], 10);
		out.push(isFinite(n) && n >= 0 ? n : 16384);
	}
	return out;
}

var methods = {
	/* ---------------- Drill (exercise) capture / replay ---------------- */

	drillStatusMeta: function(d) {
		d = d || {};
		if (d.available === false)
			return { text: _('NPU Unavailable'), tag: 'zsqm-tag-err', hint: _('NPU QoS control is unavailable') };
		if (!d.enabled)
			return { text: _('Disabled'), tag: 'zsqm-tag-neutral', hint: _('SQM disabled: even 8-queue 4096 B pass-through') };
		if (d.queue_split)
			return { text: _('Running · queue split active'), tag: 'zsqm-tag-ok', hint: _('OAF rules active; Q0–Q7 scheduled by weight') };
		if (d.profile === 'balanced')
			return { text: _('Running · balanced pass-through'), tag: 'zsqm-tag-info', hint: _('Balanced pass-through: rules kept but not used for queue split') };
		return { text: _('Running · even queues'), tag: 'zsqm-tag-warn', hint: _('Enabled but no OAF rules loaded; queues stay even at 4096 B') };
	},

	drillWeightLabel: function(d) {
		var ws = drillNormalizeWeights(d && d.weights);
		var pid = matchWeightPreset(ws, Number(d && d.strict_mask) || 0);
		for (var i = 0; i < WEIGHT_PRESETS.length; i++)
			if (WEIGHT_PRESETS[i].id === pid) return WEIGHT_PRESETS[i].label;
		return _('Custom weights');
	},

	drillTopQueue: function(d) {
		var total = Number(d && d.qtotal) || 0;
		if (total <= 0) return null;
		var best = -1, bestBytes = 0;
		for (var i = 0; i < 8; i++) {
			var b = Number((d.qbytes || [])[i]) || 0;
			if (b > bestBytes) { bestBytes = b; best = i; }
		}
		if (best < 0) return null;
		return { q: best, pct: (bestBytes * 100) / total };
	},

	drillQueueSummary: function(d) {
		var total = Number(d && d.qtotal) || 0;
		if (total <= 0) return _('No cumulative traffic');
		var parts = [];
		for (var i = 0; i < 8; i++) {
			var b = Number((d.qbytes || [])[i]) || 0;
			if (b > 0) parts.push({ q: i, pct: (b * 100) / total });
		}
		parts.sort(function(a, b) { return b.pct - a.pct; });
		var out = parts.slice(0, 2).map(function(p) { return 'Q' + p.q + ' ' + p.pct.toFixed(0) + '%'; });
		if (parts.length > 2) {
			var rest = 0;
			for (var j = 2; j < parts.length; j++) rest += parts[j].pct;
			out.push(_('other') + ' ' + rest.toFixed(0) + '%');
		}
		return out.join(' · ');
	},

	drillQueueTooltip: function(d) {
		var total = Number(d && d.qtotal) || 0;
		var lines = [_('Q0-Q7 cumulative queue bytes (total') + ' ' + fmtBytes(total) + _('）：')];
		for (var i = 0; i < 8; i++) {
			var b = Number((d.qbytes || [])[i]) || 0;
			var meta = QUEUE_META[i] || { name: 'Q' + i };
			lines.push(meta.name + _('：') + fmtBytes(b) + (total > 0 ? (' (' + (b * 100 / total).toFixed(1) + '%)') : ''));
		}
		return lines.join('\n');
	},

	drillQueueBar: function(d) {
		var total = Number(d && d.qtotal) || 0;
		var segs = [];
		for (var i = 0; i < 8; i++) {
			var b = Number((d.qbytes || [])[i]) || 0;
			if (total <= 0 || b <= 0) continue;
			var col = (QUEUE_META[i] && QUEUE_META[i].color) || '#64748b';
			segs.push(E('span', { 'style': 'width:' + ((b * 100) / total).toFixed(2) + '%;background:' + col + ';' }));
		}
		return E('div', { 'class': 'zsqm-miniq', 'role': 'img', 'aria-label': _('Q0–Q7 traffic composition:') + this.drillQueueSummary(d), 'title': this.drillQueueTooltip(d) }, segs);
	},

	drillSignedKbps: function(diffKbps) {
		var n = Number(diffKbps) || 0;
		if (!n) return '0';
		return (n > 0 ? '+' : '-') + fmtKbps(Math.abs(n));
	},

	buildDrillData: function() {
		var st = this.lastStatus || {};
		var cfg = st.config || {};
		var ar = st.autorate || {};
		var qs = Array.isArray(st.queues) ? st.queues : [];
		var rates = this.resolveShaperRates(st);
		var qB = [], qF = [], liveW = [];
		for (var i = 0; i < 8; i++) {
			var q = qs[i] || {};
			qB.push(Number(q.bytes) || 0);
			qF.push(Number(q.flows) || 0);
			liveW.push(Number(q.weight) || 4096);
		}
		var totalQ = 0;
		for (var j = 0; j < qB.length; j++) totalQ += qB[j];
		var weights = drillNormalizeWeights(
			Array.isArray(cfg.uci_weights) ? cfg.uci_weights
				: (uci.get('sqm-npu', 'wan', 'wan_weights') || ''));
		var strictMask = (cfg.strict_mask != null ? Number(cfg.strict_mask) : (cfg.strict_q0 ? 1 : 0)) || 0;
		var enabled = (st.experimental_sqm === 'Y') || !!cfg.enabled;
		var up = Number(uci.get('sqm-npu', 'wan', 'upload')) || 0;
		var down = Number(uci.get('sqm-npu', 'wan', 'download')) || 0;
		return {
			v: 1,
			available: st.available !== false,
			enabled: !!enabled,
			profile: String(cfg.profile || uci.get('sqm-npu', 'wan', 'profile') || 'smart'),
			queue_split: !!(enabled && cfg.queue_split),
			strict_mask: strictMask,
			weights: weights,
			live_weights: liveW,
			up_kbps: up,
			down_kbps: down,
			run_ul_kbps: Number(rates.ul) || 0,
			run_dl_kbps: Number(rates.dl) || 0,
			wan_phys: String(cfg.wan_phys || ''),
			qbytes: qB,
			qflows: qF,
			qtotal: totalQ,
			autorate_running: !!ar.running,
			autorate_rtt_ms: Number(ar.rtt_ms) || 0,
			autorate_delta_ms: Number(ar.delta_ms) || 0,
			autorate_state: String(ar.state || ''),
			oaf_rules: (Number(cfg.domain_rules) || 0) + (Number(cfg.sig_rules) || 0),
			oaf_present: !!cfg.oaf_db_present,
			cap_buckets: Number(cfg.cap_buckets) || 0,
			cap_buckets_max: Number(cfg.cap_buckets_max) || 0,
			host_limits: Array.isArray(st.host_limits) ? st.host_limits.length : 0,
			app_limits: Array.isArray(st.app_limits) ? st.app_limits.length : 0,
			flow_caps: Array.isArray(st.flow_caps) ? st.flow_caps.length : 0,
			policy_gen: Number(cfg.policy_gen) || 0
		};
	},

	resolveDrillSelection: function() {
		var snaps = (this.drillSnaps || []).slice().sort(function(a, b) { return (Number(a.ts) || 0) - (Number(b.ts) || 0); });
		var sel = (this.drillSelected || []).filter(function(id) {
			return snaps.some(function(s) { return s.id === id; });
		});
		if (!this.drillSelectionInit) {
			if (snaps.length)
				sel = snaps.slice(-Math.min(2, snaps.length)).map(function(s) { return s.id; });
			this.drillSelectionInit = true;
		}
		this.drillSelected = sel;
		return sel;
	},

	captureDrillSnapshot: function() {
		var self = this;
		var st = self.lastStatus || {};
		if (!st || typeof st !== 'object' || !Object.keys(st).length) {
			self.setFeedback('warn', _('Cannot capture: device state not read yet'), _('Click "Refresh" first and retry once state is loaded.'));
			self.refreshActiveView(true);
			return;
		}
		var scene = (self.drillForm && self.drillForm.scene) || 'baseline';
		if (drillSceneMeta(scene).id !== scene) scene = 'baseline';
		var note = String((self.drillForm && self.drillForm.note) || '').trim();
		var snaps = (self.drillSnaps || []).slice();
		var fallbackName = _('Drill #') + (snaps.length + 1);
		var snap = {
			id: 's' + Date.now().toString(36) + Math.random().toString(36).slice(2, 6).toLowerCase(),
			ts: Date.now(),
			scene: scene,
			name: note ? note.slice(0, 48) : fallbackName,
			data: self.buildDrillData()
		};
		snaps.push(snap);
		var dropped = 0;
		if (snaps.length > DRILL_MAX_SNAPS) {
			dropped = snaps.length - DRILL_MAX_SNAPS;
			snaps = snaps.slice(snaps.length - DRILL_MAX_SNAPS);
		}
		self.drillSnaps = snaps;
		var stored = drillSaveSnaps(snaps);
		var sel = (self.drillSelected || []).filter(function(id) {
			return snaps.some(function(s) { return s.id === id; });
		});
		if (sel.indexOf(snap.id) < 0) sel.push(snap.id);
		while (sel.length > DRILL_COMPARE_MAX) sel.shift();
		self.drillSelected = sel;
		self.drillSelectionInit = true;
		self.drillForm = { scene: scene, note: '' };
		if (stored) {
			self.setFeedback('ok', _('Drill snapshot captured:') + snap.name,
				_('Scenario:') + drillSceneLabel(scene) + ' ' + _('· selected for comparison') + (dropped ? (' ' + _('· over the limit, the oldest') + ' ' + dropped + ' ' + _('removed')) : ''));
		} else {
			self.setFeedback('warn', _('Snapshot captured (this session only)'), _('Snapshots cannot be saved automatically and will be lost after a reload; use "Export JSON" to keep them.'));
		}
		self.refreshActiveView(true);
	},

	toggleDrillSelect: function(id) {
		var self = this;
		var snaps = self.drillSnaps || [];
		var sel = (self.drillSelected || []).slice();
		var idx = sel.indexOf(id);
		if (idx >= 0) {
			sel.splice(idx, 1);
		} else {
			if (sel.length >= DRILL_COMPARE_MAX) {
				self.setFeedback('warn', _('compare up to') + ' ' + DRILL_COMPARE_MAX + ' ' + _('snapshots'), _('snapshots can be compared; uncheck one first.'));
				self.refreshActiveView(true);
				return;
			}
			sel.push(id);
		}
		self.drillSelected = sel.filter(function(x) {
			return snaps.some(function(s) { return s.id === x; });
		});
		self.drillSelectionInit = true;
		self.refreshActiveView(true);
	},

	deleteDrillSnapshot: function(id) {
		var snaps = (this.drillSnaps || []).filter(function(s) { return s.id !== id; });
		this.drillSnaps = snaps;
		this.drillSelected = (this.drillSelected || []).filter(function(x) { return x !== id; });
		if (!this.drillSelected.length)
			this.drillSelectionInit = false;
		drillSaveSnaps(snaps);
		this.setFeedback('info', _('Deleted 1 drill snapshot'), _('%s snapshots are still kept.').format(String(snaps.length)));
		this.refreshActiveView(true);
	},

	confirmDeleteDrillSnapshot: function(snap) {
		var self = this;
		ui.showModal(_('Delete Drill Snapshot'), [
			E('div', { 'class': 'zsqm-modal-body' }, [
				E('p', { 'style': 'margin:0;' }, _('Delete snapshot "') + snap.name + _('」（') + fmtDateTimeShort(snap.ts) + ' · ' + drillSceneLabel(snap.scene) + _('）？')),
				E('div', { 'class': 'zsqm-muted', 'style': 'margin:0;' }, _('Only saved snapshots are removed; the device configuration is unchanged.'))
			]),
			E('div', { 'class': 'zsqm-modal-foot button-row right' }, [
				E('button', { 'type': 'button', 'class': 'btn cbi-button', 'click': ui.hideModal }, _('Cancel')),
				E('button', {
					'type': 'button',
					'class': 'btn cbi-button cbi-button-remove',
					'click': function() {
						ui.hideModal();
						self.deleteDrillSnapshot(snap.id);
					}
				}, _('Delete'))
			])
		], 'cbi-modal', 'zsqm-modal');
	},

	confirmClearDrillSnaps: function() {
		var self = this;
		var snaps = self.drillSnaps || [];
		if (!snaps.length) {
			self.setFeedback('info', _('No snapshots to clear'), '');
			self.refreshActiveView(true);
			return;
		}
		ui.showModal(_('Clear Drill Snapshots'), [
			E('div', { 'class': 'zsqm-modal-body' }, [
				E('p', { 'style': 'margin:0;' }, _('All %s saved exercise snapshots will be deleted.').format(String(snaps.length))),
				E('div', { 'class': 'zsqm-muted', 'style': 'margin:0;' }, _('This cannot be undone; click "Export JSON" first to keep them. Device configuration is untouched.'))
			]),
			E('div', { 'class': 'zsqm-modal-foot button-row right' }, [
				E('button', { 'type': 'button', 'class': 'btn cbi-button', 'click': ui.hideModal }, _('Cancel')),
				E('button', {
					'type': 'button',
					'class': 'btn cbi-button cbi-button-remove',
					'click': function() {
						ui.hideModal();
						self.drillSnaps = [];
						self.drillSelected = [];
						self.drillSelectionInit = false;
						drillSaveSnaps([]);
						self.setFeedback('info', _('All drill snapshots cleared'), '');
						self.refreshActiveView(true);
					}
				}, _('Clear All'))
			])
		], 'cbi-modal', 'zsqm-modal');
	},

	confirmReplayDrillWeights: function(snap) {
		var self = this;
		if (!snap || !snap.data) return;
		var ws = drillNormalizeWeights(snap.data.weights);
		var cfg = (self.lastStatus && self.lastStatus.config) || {};
		var cur = drillNormalizeWeights(Array.isArray(cfg.uci_weights)
			? cfg.uci_weights : (uci.get('sqm-npu', 'wan', 'wan_weights') || ''));
		var same = ws.every(function(v, i) { return Number(v) === Number(cur[i]); });
		if (same) {
			self.setFeedback('info', _('This snapshot\'s queue weights match the current configuration'), _('No restore needed.'));
			self.refreshActiveView(true);
			return;
		}
		var splitLive = !!cfg.queue_split;
		ui.showModal(_('Restore Drill Weights'), [
			E('div', { 'class': 'zsqm-modal-body' }, [
				E('p', { 'style': 'margin:0;' }, _('Applies the Q0–Q7 queue weights of snapshot "') + snap.name + _('" to the current configuration and pushes them to the NPU.')),
				E('p', { 'class': 'zsqm-muted', 'style': 'margin:0;' }, _('Restores only queue weights (writes sqm-npu.wan.wan_weights); enable state, rate limits, OAF rules and schedules are untouched.')),
				E('div', { 'class': 'zsqm-subpanel', 'style': 'font-family:ui-monospace,SFMono-Regular,Menlo,Consolas,monospace;font-size:12px;line-height:1.6;' },
					'Q0–Q7: ' + ws.join(' ')),
				E('div', { 'class': 'zsqm-muted', 'style': 'margin:0;' },
					splitLive ? _('The queue split is active; weights will take effect immediately.') : _('The queue split is inactive; weights are saved and applied automatically once it activates.'))
			]),
			E('div', { 'class': 'zsqm-modal-foot button-row right' }, [
				E('button', { 'type': 'button', 'class': 'btn cbi-button', 'click': ui.hideModal }, _('Cancel')),
				E('button', {
					'type': 'button',
					'class': 'btn cbi-button cbi-button-action',
					'click': function() {
						ui.hideModal();
						self.weightDraft = ws.slice();
						self.refreshActiveView(true);
						self.applyWeightsHot(ws);
					}
				}, _('Apply Weights'))
			])
		], 'cbi-modal', 'zsqm-modal');
	},

	exportDrillSnaps: function() {
		var self = this;
		var snaps = self.drillSnaps || [];
		if (!snaps.length) {
			self.setFeedback('warn', _('No snapshots to export'), _('Capture at least one drill snapshot first.'));
			self.refreshActiveView(true);
			return;
		}
		var payload = {
			app: 'zte-sqm-drill',
			version: 1,
			exported_at: new Date().toISOString(),
			snapshots: snaps
		};
		try {
			var blob = new Blob([JSON.stringify(payload, null, 2)], { type: 'application/json' });
			var url = URL.createObjectURL(blob);
			var a = document.createElement('a');
			a.href = url;
			a.download = 'zte-sqm-drill-' + localTodayYmd() + '-' + fmtClock(Date.now()).replace(/:/g, '') + '.json';
			document.body.appendChild(a);
			a.click();
			document.body.removeChild(a);
			setTimeout(function() { try { URL.revokeObjectURL(url); } catch (e) {} }, 1000);
			self.setFeedback('ok', _('exported') + ' ' + snaps.length + ' ' + _('exercise snapshots'), _('File name:') + a.download + _('(metrics summary only: queues/limits/rules)'));
		} catch (e) {
			self.setFeedback('danger', _('Export failed'), (e && e.message) ? e.message : String(e));
		}
		self.refreshActiveView(true);
	},

	importDrillFile: function(file) {
		var self = this;
		if (!file) return;
		var reader = new FileReader();
		reader.onload = function() {
			var parsed;
			try {
				parsed = JSON.parse(String(reader.result || ''));
			} catch (e) {
				self.setFeedback('danger', _('Import failed: not a valid JSON file'), (e && e.message) ? e.message : String(e));
				self.refreshActiveView(true);
				return;
			}
			var incoming = Array.isArray(parsed) ? parsed : (parsed && Array.isArray(parsed.snapshots) ? parsed.snapshots : null);
			if (!incoming) {
				self.setFeedback('danger', _('Import failed: missing snapshots array'), _('Use the format generated by "Export JSON" on this page.'));
				self.refreshActiveView(true);
				return;
			}
			var existing = (self.drillSnaps || []).slice();
			var added = 0, replaced = 0, skipped = 0;
			incoming.forEach(function(raw) {
				if (!raw || typeof raw !== 'object' || !raw.data || typeof raw.data !== 'object' || !raw.ts) {
					skipped++;
					return;
				}
				var id = raw.id ? String(raw.id) : ('s' + Date.now().toString(36) + Math.random().toString(36).slice(2, 6).toLowerCase());
				var scene = (raw.scene && drillSceneMeta(raw.scene).id === raw.scene) ? raw.scene : 'custom';
				var item = {
					id: id,
					ts: Number(raw.ts) || Date.now(),
					scene: scene,
					name: String(raw.name || _('Imported Snapshots')).slice(0, 48),
					data: raw.data
				};
				var existingIdx = -1;
				for (var i = 0; i < existing.length; i++) {
					if (existing[i].id === id) { existingIdx = i; break; }
				}
				if (existingIdx >= 0) {
					existing[existingIdx] = item;
					replaced++;
				} else {
					existing.push(item);
					added++;
				}
			});
			existing.sort(function(a, b) { return (Number(a.ts) || 0) - (Number(b.ts) || 0); });
			var trimmed = 0;
			if (existing.length > DRILL_MAX_SNAPS) {
				trimmed = existing.length - DRILL_MAX_SNAPS;
				existing = existing.slice(existing.length - DRILL_MAX_SNAPS);
			}
			self.drillSnaps = existing;
			self.drillSelected = [];
			self.drillSelectionInit = false;
			var stored = drillSaveSnaps(existing);
			var details = [];
			if (replaced) details.push(_('covers') + ' ' + replaced + ' ' + _('snapshots with the same ID'));
			if (skipped) details.push(_('skipped') + ' ' + skipped + ' ' + _('invalid entries'));
			if (trimmed) details.push(_('over the limit; removing the oldest') + ' ' + trimmed + ' ' + _('entries'));
			if (!stored) details.push(_('Snapshots cannot be saved automatically and will not survive a reload'));
			if (added || replaced) {
				self.setFeedback('ok', _('exercise snapshots imported: added') + ' ' + added + ' ' + _('entries') + (replaced ? (_(', covers') + ' ' + replaced + ' ' + _('entries')) : ''),
					details.join(' · '));
			} else {
				self.setFeedback('warn', _('No snapshots imported'), details.join(' · ') || _('File is empty or unsupported.'));
			}
			self.refreshActiveView(true);
		};
		reader.onerror = function() {
			self.setFeedback('danger', _('Import failed: cannot read file'), '');
			self.refreshActiveView(true);
		};
		reader.readAsText(file);
	},

	renderDrillPanel: function() {
		var self = this;
		var snaps = (this.drillSnaps || []).slice().sort(function(a, b) { return (Number(a.ts) || 0) - (Number(b.ts) || 0); });
		this.resolveDrillSelection();
		var selIds = this.drillSelected || [];
		var selSnaps = snaps.filter(function(s) { return selIds.indexOf(s.id) >= 0; });
		var cur = {
			id: 'current',
			ts: Date.now(),
			scene: 'current',
			name: _('Live'),
			data: this.buildDrillData()
		};
		var columns = selSnaps.map(function(s) {
			return { kind: 'snap', ref: s, data: s.data, ts: s.ts, name: s.name, scene: s.scene };
		});
		columns.push({ kind: 'current', data: cur.data, ts: cur.ts, name: _('Live'), scene: 'current' });

		var baseline = null, latest = null;
		if (selSnaps.length >= 2) {
			baseline = selSnaps[0].data;
			latest = selSnaps[selSnaps.length - 1].data;
		} else if (selSnaps.length === 1) {
			baseline = selSnaps[0].data;
			latest = cur.data;
		}

		var rows = [
			{
				label: _('Run Status'),
				hint: _('Queue split requires: enabled, smart priority, OAF rules loaded.'),
				cell: function(d) {
					var m = self.drillStatusMeta(d);
					return { main: m.text, tag: m.tag, title: m.hint };
				},
				delta: function(a, b) {
					var ma = self.drillStatusMeta(a), mb = self.drillStatusMeta(b);
					if (ma.text === mb.text) return null;
					var good = (mb.tag === 'zsqm-tag-ok' && ma.tag !== 'zsqm-tag-ok');
					var bad = (ma.tag === 'zsqm-tag-ok' && mb.tag !== 'zsqm-tag-ok');
					return { text: _('State Change'), cls: good ? 'is-good' : (bad ? 'is-bad' : '') };
				}
			},
			{
				label: _('Traffic Priority Mode'),
				hint: _('Smart priority: split Q0–Q7 once OAF rules load; balanced pass-through: keep rules but force even 4096 B.'),
				cell: function(d) {
					return {
						main: d.profile === 'balanced' ? _('Balanced pass-through') : _('Smart Queue Priority'),
						sub: d.queue_split ? _('Queues scheduled by weight') : (d.enabled ? (d.profile === 'balanced' ? _('Forced even') : _('Waiting for OAF rules')) : _('Disabled'))
					};
				},
				delta: function(a, b) { return a.profile === b.profile ? null : { text: _('Mode Change'), cls: '' }; }
			},
			{
				label: _('UL/DL Limits (Configured)'),
				hint: _('Configured upload / download values in UCI (0 = unlimited); the second row is the live shaper rate.'),
				cell: function(d) {
					var up = Number(d.up_kbps) || 0, dn = Number(d.down_kbps) || 0;
					var sub = '';
					if (d.enabled && (d.run_ul_kbps || d.run_dl_kbps)) {
						sub = _('running ↑') + ' ' + fmtLiveRateKbps(d.run_ul_kbps) + ' · ↓ ' + fmtLiveRateKbps(d.run_dl_kbps);
						if (d.autorate_running) sub += ' · Autorate';
					}
					return {
						main: '↑ ' + (up > 0 ? fmtKbps(up) : _('Unlimited')) + ' · ↓ ' + (dn > 0 ? fmtKbps(dn) : _('Unlimited')),
						sub: sub
					};
				},
				delta: function(a, b) {
					var parts = [];
					var du = (Number(b.up_kbps) || 0) - (Number(a.up_kbps) || 0);
					var dd = (Number(b.down_kbps) || 0) - (Number(a.down_kbps) || 0);
					if (du) parts.push('↑ ' + self.drillSignedKbps(du));
					if (dd) parts.push('↓ ' + self.drillSignedKbps(dd));
					return parts.length ? { text: parts.join(' · '), cls: '' } : null;
				}
			},
			{
				label: _('Queue Weights'),
				hint: _('Q0–Q7 DWRR weights (configured); saved but unused until the split is active. Hover for all 8 weights.'),
				cell: function(d) {
					var ws = drillNormalizeWeights(d.weights);
					return {
						main: self.drillWeightLabel(d),
						sub: d.queue_split ? _('Active') : _('Inactive'),
						title: _('Q0–Q7 weights:') + ws.join(' ')
					};
				},
				delta: function(a, b) {
					var wa = drillNormalizeWeights(a.weights).join(',');
					var wb = drillNormalizeWeights(b.weights).join(',');
					return wa === wb ? null : { text: _('Weights changed'), cls: '' };
				}
			},
			{
				label: _('Queue Traffic Composition'),
				hint: _('Q0–Q7 cumulative byte share (by queue, not instantaneous depth); hover for all 8 queues.'),
				cell: function(d) {
					var total = Number(d.qtotal) || 0;
					return {
						main: total > 0 ? self.drillQueueSummary(d) : _('No cumulative traffic'),
						bar: self.drillQueueBar(d),
						sub: _('cumulative total') + ' ' + fmtBytes(total),
						muted: total <= 0
					};
				},
				delta: function(a, b) {
					var ta = self.drillTopQueue(a), tb = self.drillTopQueue(b);
					if (!ta && !tb) return null;
					var sa = ta ? ('Q' + ta.q + ' ' + ta.pct.toFixed(0) + '%') : '—';
					var sb = tb ? ('Q' + tb.q + ' ' + tb.pct.toFixed(0) + '%') : '—';
					if (sa === sb) return null;
					return { text: _('primary queue') + ' ' + sa + ' → ' + sb, cls: '' };
				}
			},
			{
				label: _('Cumulative Queue Traffic'),
				hint: _('Total Q0–Q7 cumulative bytes, growing with uptime; reset to zero by Reset Counters.'),
				cell: function(d) {
					return { main: fmtBytes(d.qtotal), sub: d.qtotal > 0 ? _('Cumulative basis') : _('No traffic yet') };
				},
				delta: function(a, b) {
					var diff = (Number(b.qtotal) || 0) - (Number(a.qtotal) || 0);
					if (!diff) return null;
					return { text: (diff > 0 ? '+' : '-') + fmtBytes(Math.abs(diff)), cls: '' };
				}
			},
			{
				label: 'Autorate RTT',
				hint: _('Available only while Autorate runs; lower is better, Δ is the delay delta from the baseline.'),
				cell: function(d) {
					if (!d.autorate_running)
						return { main: _('Not running'), sub: _('Autorate disabled or idle'), muted: true };
					var delta = Number(d.autorate_delta_ms) || 0;
					return {
						main: (Number(d.autorate_rtt_ms) || 0).toFixed(1) + ' ms',
						sub: 'Δ ' + (delta >= 0 ? '+' : '') + delta.toFixed(1) + ' ms' + (d.autorate_state ? (' · ' + d.autorate_state) : '')
					};
				},
				delta: function(a, b) {
					if (!a.autorate_running || !b.autorate_running) return null;
					var diff = (Number(b.autorate_rtt_ms) || 0) - (Number(a.autorate_rtt_ms) || 0);
					if (Math.abs(diff) < 0.05) return null;
					return { text: (diff > 0 ? '▲ +' : '▼ ') + diff.toFixed(1) + ' ms', cls: diff > 0 ? 'is-bad' : 'is-good' };
				}
			},
			{
				label: _('OAF Rules & Database'),
				hint: _('Queue split requires OAF rules > 0; without a rule database, app identification falls back to port/protocol.'),
				cell: function(d) {
					return {
						main: (Number(d.oaf_rules) || 0) + ' ' + _('rules'),
						sub: (d.oaf_present ? _('Rule DB installed') : _('Rule DB not installed')) +
							(d.enabled && d.profile !== 'balanced' && !d.queue_split && d.oaf_rules > 0 ? ' ' + _('· not classified') : '')
					};
				},
				delta: function(a, b) {
					var diff = (Number(b.oaf_rules) || 0) - (Number(a.oaf_rules) || 0);
					if (!diff) return null;
					return { text: (diff > 0 ? '+' : '') + diff + ' ' + _('entries'), cls: '' };
				}
			},
			{
				label: _('Hardware Limit Rules'),
				hint: _('Host limits + app limits (PLCR-4K); per-flow limits counted separately.'),
				cell: function(d) {
					var hl = Number(d.host_limits) || 0, al = Number(d.app_limits) || 0, fl = Number(d.flow_caps) || 0;
					return {
						main: (hl + al) + ' ' + _('host/application rules'),
						sub: _('host') + ' ' + hl + ' ' + _('· application') + ' ' + al + (fl ? (' ' + _('· single flow') + ' ' + fl) : '')
					};
				},
				delta: function(a, b) {
					var x = (Number(a.host_limits) || 0) + (Number(a.app_limits) || 0);
					var y = (Number(b.host_limits) || 0) + (Number(b.app_limits) || 0);
					if (x === y) return null;
					return { text: (y - x > 0 ? '+' : '') + (y - x) + ' ' + _('entries'), cls: '' };
				}
			},
			{
				label: _('Hardware Flow Buckets'),
				hint: _('PLCR-4K flow buckets used / max.'),
				cell: function(d) {
					return { main: (Number(d.cap_buckets) || 0) + ' / ' + (Number(d.cap_buckets_max) || 0) };
				},
				delta: function(a, b) {
					var diff = (Number(b.cap_buckets) || 0) - (Number(a.cap_buckets) || 0);
					if (!diff) return null;
					return { text: (diff > 0 ? '+' : '') + diff + ' ' + _('buckets'), cls: '' };
				}
			}
		];

		var cellNode = function(c) {
			if (!c) return E('span', { 'class': 'zsqm-muted' }, '—');
			var kids = [];
			if (c.tag) {
				kids.push(E('span', { 'class': 'zsqm-tag ' + c.tag }, c.main));
			} else {
				kids.push(E('span', { 'class': 'zsqm-drill-cell-main' + (c.muted ? ' zsqm-muted' : '') }, c.main));
			}
			if (c.bar) kids.push(c.bar);
			if (c.sub) kids.push(E('span', { 'class': 'zsqm-drill-cell-sub' }, c.sub));
			var attrs = { 'class': 'zsqm-drill-cell' };
			if (c.title) attrs.title = c.title;
			return E('div', attrs, kids);
		};

		var fileInput = E('input', {
			'type': 'file',
			'accept': '.json,application/json',
			'style': 'display:none;',
			'change': function(ev) {
				var f = ev && ev.target && ev.target.files ? ev.target.files[0] : null;
				if (f) self.importDrillFile(f);
				if (ev && ev.target) ev.target.value = '';
			}
		});

		var toolbar = E('div', { 'class': 'zsqm-drill-toolbar' }, [
			E('label', { 'class': 'zsqm-drill-field' }, [
				E('span', {}, _('Drill Scenario')),
				E('select', {
					'class': 'cbi-input-select',
					'aria-label': _('Drill Scenario'),
					'change': function(ev) { self.drillForm.scene = ev.target.value; }
				}, DRILL_SCENES.map(function(sc) {
					var attrs = { 'value': sc.id };
					if ((self.drillForm && self.drillForm.scene) === sc.id) attrs.selected = 'selected';
					return E('option', attrs, sc.label);
				}))
			]),
			E('label', { 'class': 'zsqm-drill-field zsqm-drill-grow' }, [
				E('span', {}, _('Note (optional)')),
				E('input', {
					'type': 'text',
					'class': 'cbi-input-text',
					'maxlength': '48',
					'placeholder': _('e.g. after limiting gaming to 20 Mbps'),
					'value': (self.drillForm && self.drillForm.note) || '',
					'input': function(ev) { self.drillForm.note = ev.target.value; }
				})
			]),
			E('div', { 'class': 'zsqm-drill-actions' }, [
				E('button', {
					'type': 'button',
					'class': 'cbi-button cbi-button-add',
					'title': _('Save the current device state as a snapshot without changing configuration'),
					'click': function() { self.captureDrillSnapshot(); }
				}, _('Capture Snapshot')),
				E('button', {
					'type': 'button',
					'class': 'cbi-button',
					'title': _('Re-read device state (this tab does not poll to avoid interrupting edits)'),
					'click': function() { self.fetchPanelData(false); }
				}, _('Refresh')),
				E('button', {
					'type': 'button',
					'class': 'cbi-button',
					'title': _('Export all snapshots as JSON for archiving or importing elsewhere'),
					'click': function() { self.exportDrillSnaps(); }
				}, _('Export JSON')),
				E('button', {
					'type': 'button',
					'class': 'cbi-button',
					'title': _('Merge snapshots from JSON (same ID overwritten)'),
					'click': function() { fileInput.click(); }
				}, _('Import JSON')),
				E('button', {
					'type': 'button',
					'class': 'cbi-button cbi-button-remove',
					'title': _('Delete all saved snapshots'),
					'click': function() { self.confirmClearDrillSnaps(); }
				}, _('Clear')),
				fileInput
			])
		]);

		var snapRows = snaps.slice().reverse().map(function(s) {
			var isSel = selIds.indexOf(s.id) >= 0;
			var sm = self.drillStatusMeta(s.data);
			return E('tr', { 'data-snap-id': s.id }, [
				E('td', {}, [
					E('label', { 'class': 'zsqm-drill-pick', 'title': _('Toggle selection for comparison') }, [
						E('input', {
							'type': 'checkbox',
							'checked': isSel ? 'checked' : null,
							'aria-label': _('Select snapshots to compare:') + s.name,
							'change': function() { self.toggleDrillSelect(s.id); }
						}),
						E('span', {}, isSel ? _('Selected') : _('Select'))
					])
				]),
				E('td', {}, [E('span', { 'class': 'zsqm-tag ' + drillSceneMeta(s.scene).tag }, drillSceneLabel(s.scene))]),
				E('td', { 'style': 'font-weight:600;word-break:break-word;' }, s.name),
				E('td', { 'style': 'white-space:nowrap;font-variant-numeric:tabular-nums;' }, fmtDateTimeShort(s.ts)),
				E('td', {}, [E('span', { 'class': 'zsqm-tag ' + sm.tag }, sm.text)]),
				E('td', { 'style': 'font-size:12px;white-space:nowrap;' },
					(Number(s.data.oaf_rules) || 0) + ' ' + _('rules ·') + ' ' + (s.data.queue_split ? _('Queue split') : (s.data.enabled ? _('Queue split off') : _('Disabled')))),
				E('td', {}, [
					E('div', { 'class': 'zsqm-btn-row' }, [
						E('button', {
							'type': 'button',
							'class': 'cbi-button zsqm-btn-sm',
							'title': _('Apply this snapshot\'s Q0–Q7 weights to the current device (confirms first)'),
							'click': function() { self.confirmReplayDrillWeights(s); }
						}, _('Restore Weights')),
						E('button', {
							'type': 'button',
							'class': 'cbi-button zsqm-btn-sm',
							'title': _('Delete snapshot'),
							'click': function() { self.confirmDeleteDrillSnapshot(s); }
						}, _('Delete'))
					])
				])
			]);
		});

		var compareThs = [
			E('th', { 'class': 'zsqm-drill-metric' }, [
				E('span', {}, _('Drill Metrics')),
				E('span', { 'class': 'zsqm-drill-metric-hint' }, _('Repeated drill flow: capture → adjust policy/load → capture again → compare here'))
			])
		];
		columns.forEach(function(col) {
			var meta = col.kind === 'current'
				? { tag: 'zsqm-tag-ok', label: _('Live') }
				: { tag: drillSceneMeta(col.scene).tag, label: drillSceneLabel(col.scene) };
			compareThs.push(E('th', { 'class': 'is-snap-col' }, [
				E('div', { 'class': 'zsqm-drill-col-head' }, [
					E('span', { 'class': 'zsqm-tag ' + meta.tag }, meta.label),
					E('span', { 'class': 'zsqm-drill-col-name' }, col.kind === 'current' ? _('Current') : col.name),
					E('span', { 'class': 'zsqm-drill-col-sub' }, fmtDateTimeShort(col.ts))
				])
			]));
		});
		if (baseline && latest) {
			compareThs.push(E('th', { 'style': 'min-width:140px;' }, [
				E('div', { 'class': 'zsqm-drill-col-head' }, [
					E('span', { 'class': 'zsqm-drill-col-name' }, _('Change')),
					E('span', { 'class': 'zsqm-drill-col-sub' },
						selSnaps.length >= 2 ? _('Latest snapshot − earliest snapshot') : _('Live − snapshot'))
				])
			]));
		}

		var compareTrs = rows.map(function(row) {
			var tds = [
				E('td', { 'class': 'zsqm-drill-metric' }, [
					E('span', {}, row.label),
					row.hint ? E('span', { 'class': 'zsqm-drill-metric-hint' }, row.hint) : null
				].filter(function(x) { return x != null; }))
			];
			columns.forEach(function(col) {
				tds.push(E('td', {}, [cellNode(row.cell(col.data))]));
			});
			if (baseline && latest) {
				var dlt = row.delta ? row.delta(baseline, latest) : null;
				tds.push(E('td', {}, [
					dlt
						? E('span', { 'class': ('zsqm-delta ' + (dlt.cls || '')).trim() }, dlt.text)
						: E('span', { 'class': 'zsqm-muted' }, '—')
				]));
			}
			return E('tr', {}, tds);
		});

		var listCard = snaps.length
			? E('div', { 'class': 'zsqm-card', 'style': 'margin-bottom:14px;' }, [
				E('div', { 'class': 'zsqm-sec-hd' }, [
					E('div', { 'class': 'zsqm-sec-title' }, _('Captured snapshots (') + snaps.length + ' / ' + DRILL_MAX_SNAPS + _('）')),
					E('span', { 'class': 'zsqm-muted' }, _('Select 2–') + DRILL_COMPARE_MAX + ' ' + _('to compare; when none are selected, the two most recent are compared'))
				]),
				E('div', { 'class': 'zsqm-drill-table-wrap' }, [
					E('table', { 'class': 'zsqm-table zsqm-drill-table' }, [
						E('thead', {}, [
							E('tr', {}, [_('Compare'), _('Scenario'), _('Name'), _('Captured'), _('Run Status'), _('Rules / Queue'), _('Actions')].map(function(h) {
								return E('th', {}, h);
							}))
						]),
						E('tbody', {}, snapRows)
					])
				])
			])
			: E('div', { 'class': 'zsqm-card', 'style': 'margin-bottom:14px;' }, [
				E('div', { 'class': 'zsqm-drill-empty' }, [
					E('strong', {}, _('No drill snapshots yet.')),
					E('div', {}, _('Steps: 1) pick a drill scenario above and run the matching traffic → 2) click "Capture Snapshot" for a baseline → 3) change weights/limits or load and capture again → 4) compare runs below and use "Restore Weights" if needed.')),
					E('div', {}, _('Snapshots record queue composition, rate limits, weights, RTT and rule/flow state; the device configuration is never changed. Export to JSON to keep a copy.'))
				])
			]);

		var compareCard = E('div', { 'class': 'zsqm-card' }, [
			E('div', { 'class': 'zsqm-sec-hd' }, [
				E('div', { 'class': 'zsqm-sec-title' },
					_('Multi-Run Comparison') + (selSnaps.length ? (_('（') + selSnaps.length + ' ' + _('snapshots + current)')) : _('(current state only)'))),
				E('span', { 'class': 'zsqm-muted' },
					selSnaps.length >= 2
						? _('Change column = latest − earliest; colors only indicate better/worse for RTT/state')
						: (selSnaps.length === 1
							? _('Change column = live − snapshot; colors only indicate better/worse for RTT/state')
							: _('Select snapshots above to compare multiple runs with the live state')))
			]),
			snaps.length
				? E('div', { 'class': 'zsqm-drill-table-wrap' }, [
					E('table', { 'class': 'zsqm-table zsqm-drill-table zsqm-drill-compare' }, [
						E('thead', {}, [E('tr', {}, compareThs)]),
						E('tbody', {}, compareTrs)
					])
				])
				: E('div', { 'class': 'zsqm-muted' }, _('Capture at least 1 snapshot to see metrics compared with the live state here.'))
		]);

		return E('div', {}, [
			E('div', { 'class': 'zsqm-card', 'style': 'margin-bottom:14px;' }, [
				E('div', { 'class': 'zsqm-sec-hd' }, [
					E('div', { 'class': 'zsqm-sec-title' }, _('Drill Capture & Replay')),
					E('span', { 'class': 'zsqm-muted' }, _('Records metric summaries only and never changes the device configuration · up to %s entries').format(String(DRILL_MAX_SNAPS)))
				]),
				toolbar
			]),
			listCard,
			compareCard
		]);
	},
};

return baseclass.extend({ methods: methods, loadSnaps: drillLoadSnaps });
