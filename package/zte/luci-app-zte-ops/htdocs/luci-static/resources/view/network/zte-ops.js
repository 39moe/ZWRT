/*
 * ZWRT operations toolkit console.
 *
 * One page for the on-device zte-ops helpers: NPU acceleration-path
 * diagnosis, the per-client traffic ledger, PON optical health, the
 * automatic policy loop and the diagnostics bundle.
 */
'use strict';
'require view';
'require fs';
'require ui';

function fmtBytes(n) {
	n = Number(n) || 0;
	if (n >= 1099511627776) return (n / 1099511627776).toFixed(2) + ' TB';
	if (n >= 1073741824) return (n / 1073741824).toFixed(2) + ' GB';
	if (n >= 1048576) return (n / 1048576).toFixed(2) + ' MB';
	if (n >= 1024) return (n / 1024).toFixed(1) + ' KB';
	return String(n) + ' B';
}

function fmtTs(t) {
	if (!t) return '-';
	var d = new Date(Number(t) * 1000);
	return d.toLocaleString();
}

return view.extend({
	TOOL: '/usr/sbin/zte-ops',

	handleSaveApply: null,
	handleSave: null,
	handleReset: null,

	isReadOnly: function() {
		try {
			return (typeof L !== 'undefined' && typeof L.hasViewPermission === 'function' &&
				L.hasViewPermission() === false);
		} catch (e) {
			return false;
		}
	},

	runJson: function(args) {
		return fs.exec(this.TOOL, args).then(function(res) {
			var out = null;
			try { out = JSON.parse((res && res.stdout) ? res.stdout : '{}'); } catch (e) { out = null; }
			if (out && out.ok === true)
				return out;
			if (out && out.ok === false)
				return { ok: false, error: out.error || ((res && (res.stderr || res.stdout)) ? String(res.stderr || res.stdout).trim() : '') || _('command failed') };
			return { ok: false, error: (res && (res.stderr || res.stdout)) ? String(res.stderr || res.stdout).trim() : _('command failed') };
		}).catch(function(err) {
			return { ok: false, error: (err && err.message) ? err.message : String(err) };
		});
	},

	load: function() {
		var self = this;
		return Promise.all([
			self.runJson([ 'flow', '--json' ]),
			self.runJson([ 'usage', '--json' ]),
			self.runJson([ 'fiber', '--json', '--history', '60' ]),
			self.runJson([ 'policy', '--json' ])
		]);
	},

	renderFlow: function(d) {
		if (!d || d.ok !== true)
			return E('div', { 'class': 'cbi-value' }, [
				E('span', { 'class': 'cbi-value-title' }, [ _('Acceleration diagnosis') ]),
				E('div', { 'class': 'cbi-value-field' }, [ _('Unable to read NPU status') + ': ' + ((d && d.error) || '-') ])
			]);
		var s = d.summary || {};
		var rows = (d.top || []).map(function(f) {
			return E('tr', {}, [
				E('td', {}, [ f.tuple || '-' ]),
				E('td', {}, [ String(f.queue) ]),
				E('td', {}, [ f.flags || '-' ]),
				E('td', { 'style': 'text-align:right' }, [ fmtBytes(f.bytes) ])
			]);
		});
		return E('div', {}, [
			E('p', { 'class': 'cbi-muted' }, [
				_('conntrack') + ' ' + (s.conntrack_total || 0) +
				' · UDP/TCP ' + (s.conntrack_udp_tcp || 0) +
				' · ' + _('hardware offloaded') + ' ' + (s.ct_matched || 0) +
				' · ' + _('software path only') + ' ' + (s.ct_software_only || 0) +
				' · ' + _('hardware flows') + ' ' + (s.flows || 0) +
				' (ZCAM ' + (s.total_zcam || 0) + ' / DDR ' + (s.total_ddr || 0) + ')' +
				' · QOS flags 0x' + (Number(s.qos_flags) || 0).toString(16)
			]),
			E('table', { 'class': 'table' }, [
				E('thead', {}, E('tr', {}, [
					E('th', {}, [ _('5-tuple') ]),
					E('th', {}, [ _('Queue') ]),
					E('th', {}, [ _('Flags') ]),
					E('th', { 'style': 'text-align:right' }, [ _('Bytes') ])
				])),
				E('tbody', {}, rows.length ? rows :
					E('tr', {}, [ E('td', { 'colspan': '4', 'class': 'cbi-muted' }, [ _('No hardware flows yet') ]) ]))
			])
		]);
	},

	renderUsage: function(d) {
		if (!d || d.ok !== true)
			return E('div', { 'class': 'cbi-value' }, [
				E('div', { 'class': 'cbi-value-field' }, [ _('No usable usage records yet') ])
			]);
		var rows = (d.clients || []).map(function(c) {
			var apps = (c.apps || []).slice(0, 3).map(function(a) {
				return 'app#' + a.app_id + ' ' + fmtBytes(a.bytes);
			}).join(' · ');
			return E('tr', {}, [
				E('td', {}, [ c.mac ]),
				E('td', {}, [ fmtBytes(c.today_rx) + ' / ' + fmtBytes(c.today_tx) ]),
				E('td', {}, [ fmtBytes(c.month_rx) + ' / ' + fmtBytes(c.month_tx) ]),
				E('td', { 'class': 'cbi-muted' }, [ apps || '-' ])
			]);
		});
		return E('div', {}, [
			E('p', { 'class': 'cbi-muted' }, [
				_('Per-client totals (down / up) from the SQM hardware snapshot, kept in /tmp/run/zte-ops (tmpfs)')
			]),
			E('table', { 'class': 'table' }, [
				E('thead', {}, E('tr', {}, [
					E('th', {}, [ _('MAC') ]),
					E('th', {}, [ _('Today down/up') ]),
					E('th', {}, [ _('Month down/up') ]),
					E('th', {}, [ _('Top apps') ])
				])),
				E('tbody', {}, rows.length ? rows :
					E('tr', {}, [ E('td', { 'colspan': '4', 'class': 'cbi-muted' }, [ _('No usage records yet') ]) ]))
			])
		]);
	},

	renderFiber: function(d) {
		if (!d || d.ok !== true)
			return E('div', { 'class': 'cbi-value' }, [
				E('div', { 'class': 'cbi-value-field' }, [ _('No optical samples yet') ])
			]);
		var last = d.last;
		var t = d.thresholds || {};
		var alerts = (d.alerts || []).map(function(a) {
			return a.metric + '=' + a.value + ' @ ' + fmtTs(a.ts);
		}).join('; ');
		return E('div', {}, [
			E('p', { 'class': 'cbi-muted' }, [
				last ? ('Rx ' + last.rx + ' dBm · Tx ' + last.tx + ' dBm · ' +
					_('Temperature') + ' ' + last.temp + ' °C · ' +
					_('Bias') + ' ' + last.bias + ' mA · ' +
					_('Sampled at') + ' ' + fmtTs(last.ts))
				     : _('No valid DDM samples yet'),
				t ? E('span', {}, [ '  ' + _('Thresholds') + ': Rx≥' + t.rx_min_dbm +
						    ', Tx ' + t.tx_min_dbm + '..' + t.tx_max_dbm +
						    ', T≤' + t.temp_max_c ]) : ''
			]),
			alerts ? E('p', { 'class': 'alert-message warning' }, [ _('Recent alerts') + ': ' + alerts ]) : null
		]);
	},

	renderPolicy: function(d) {
		if (!d || d.ok !== true)
			return E('div', {}, [ E('p', { 'class': 'cbi-muted' }, [ _('Unable to read automatic policy state') ]) ]);
		var ro = this.isReadOnly();
		var rows = (d.entries || []).map(function(e) {
			var kind = e.kind === 'q' ? _('Not admitted (quarantined)')
				 : e.kind === 'r' ? _('Audit rule hit action')
				 : _('Monthly quota');
			return E('tr', {}, [
				E('td', {}, [ kind ]),
				E('td', {}, [ e.mac ]),
				E('td', {}, [ e.section ]),
				E('td', {}, [ e.until ? fmtTs(e.until) : _('Until authorized') ]),
				E('td', { 'class': 'cbi-muted' }, [ e.ref || '-' ])
			]);
		});
		var lines = [
			E('p', { 'class': 'cbi-muted' }, [
				d.enabled ? _('Automatic policy is currently enabled.')
					  : _('Automatic policy is currently disabled (default).'),
				' ',
				_('To enable it, set enabled=1 in the policy section of /etc/config/zte_ops. It writes SQM mac_policy entries (zops_* sections) for unadmitted clients, clients hitting audit rules, and clients over their monthly quota.')
			])
		];
		if (ro) {
			lines.push(E('p', { 'class': 'cbi-muted' }, [ _('Read-only account: write actions are hidden.') ]));
		} else {
			lines.push(E('p', {}, [ E('button', {
				'type': 'button',
				'class': 'cbi-button cbi-button-apply',
				'click': ui.createHandlerFn(this, function() {
					return this.runJson([ 'policy', 'tick', '--json' ]).then(function(r) {
						if (!r || r.ok !== true) {
							ui.addNotification(null, E('p', {}, [
								_('Policy tick failed: ') + ((r && r.error) || '-') ]), 'danger');
						} else {
							ui.addNotification(null, E('p', {}, [
								_('Policy tick finished, changes: ') + (r.changes || 0) ]), 'notice');
						}
						setTimeout(function() { window.location.reload(); }, 800);
					});
				})
			}, [ _('Run policy tick now') ]) ]));
		}
		lines.push(E('table', { 'class': 'table' }, [
			E('thead', {}, E('tr', {}, [
				E('th', {}, [ _('Type') ]),
				E('th', {}, [ _('MAC') ]),
				E('th', {}, [ _('SQM section') ]),
				E('th', {}, [ _('Expires') ]),
				E('th', {}, [ _('Source') ])
			])),
			E('tbody', {}, rows.length ? rows :
				E('tr', {}, [ E('td', { 'colspan': '5', 'class': 'cbi-muted' }, [ _('No automatic policy entries') ]) ]))
		]));
		return E('div', {}, lines);
	},

	renderBundle: function() {
		var out = E('pre', { 'class': 'cbi-muted', 'style': 'white-space:pre-wrap;' }, [ '' ]);
		var lines = [
			E('p', { 'class': 'cbi-muted' }, [
				_('Collects NPU flow table, audit metrics, SQM/NPU/PON state, logs and sanitized configs into /tmp/zte-ops-bundle.tar.gz (no automatic upload).')
			])
		];
		if (this.isReadOnly()) {
			lines.push(E('p', { 'class': 'cbi-muted' }, [ _('Read-only account: write actions are hidden.') ]));
		} else {
			lines.push(E('p', {}, [ E('button', {
				'type': 'button',
				'class': 'cbi-button cbi-button-neutral',
				'click': ui.createHandlerFn(this, function() {
					var self = this;
					return fs.exec(self.TOOL, [ 'bundle' ]).then(function(res) {
						out.textContent = (res && (res.stdout || res.stderr)) ? String(res.stdout || res.stderr).trim() : '';
						if (res && res.code !== 0)
							ui.addNotification(null, E('p', {}, [ _('Failed to build diagnostics bundle') ]), 'danger');
					}).catch(function(err) {
						out.textContent = String(err && err.message ? err.message : err);
					});
				})
			}, [ _('Generate diagnostics bundle') ]) ]));
		}
		lines.push(E('p', {}, [ out ]));
		return E('div', {}, lines);
	},

	render: function(data) {
		return E('div', { 'class': 'cbi-map' }, [
			E('h2', {}, [ _('ZWRT Ops Toolkit') ]),
			E('div', { 'class': 'cbi-map-descr' }, [
				_('NPU acceleration diagnosis, per-client traffic ledger, PON optical health, automatic policy loop and diagnostics bundle.')
			]),
			E('div', { 'class': 'cbi-section' }, [
				E('h3', {}, [ _('Acceleration diagnosis (NPU flow table + conntrack)') ]),
				this.renderFlow(data[0])
			]),
			E('div', { 'class': 'cbi-section' }, [
				E('h3', {}, [ _('Traffic ledger') ]),
				this.renderUsage(data[1])
			]),
			E('div', { 'class': 'cbi-section' }, [
				E('h3', {}, [ _('Optical health') ]),
				this.renderFiber(data[2])
			]),
			E('div', { 'class': 'cbi-section' }, [
				E('h3', {}, [ _('Automatic policy loop') ]),
				this.renderPolicy(data[3])
			]),
			E('div', { 'class': 'cbi-section' }, [
				E('h3', {}, [ _('Diagnostics bundle') ]),
				this.renderBundle.call(this)
			])
		]);
	}
});
