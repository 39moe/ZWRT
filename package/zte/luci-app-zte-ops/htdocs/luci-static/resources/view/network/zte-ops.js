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

	runJson: function(args) {
		return fs.exec(this.TOOL, args).then(function(res) {
			var out = null;
			if (res && res.code === 0) {
				try { out = JSON.parse(res.stdout || '{}'); } catch (e) { out = null; }
			}
			if (!out)
				return { ok: false, error: (res && (res.stderr || res.stdout)) ? String(res.stderr || res.stdout).trim() : _('command failed') };
			return out;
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
				E('span', { 'class': 'cbi-value-title' }, '加速诊断'),
				E('div', { 'class': 'cbi-value-field' }, [ _('无法读取 NPU 状态') + '：' + ((d && d.error) || '-') ])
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
				' · ' + _('已硬件加速') + ' ' + (s.ct_matched || 0) +
				' · ' + _('仅软件路径') + ' ' + (s.ct_software_only || 0) +
				' · ' + _('硬件流表') + ' ' + (s.flows || 0) +
				' (ZCAM ' + (s.total_zcam || 0) + ' / DDR ' + (s.total_ddr || 0) + ')' +
				' · QOS flags 0x' + (Number(s.qos_flags) || 0).toString(16)
			]),
			E('table', { 'class': 'table' }, [
				E('thead', {}, E('tr', {}, [
					E('th', {}, [ _('五元组') ]),
					E('th', {}, [ _('队列') ]),
					E('th', {}, [ _('标志') ]),
					E('th', { 'style': 'text-align:right' }, [ _('字节') ])
				])),
				E('tbody', {}, rows.length ? rows :
					E('tr', {}, [ E('td', { 'colspan': '4', 'class': 'cbi-muted' }, [ _('暂无硬件流') ]) ]))
			])
		]);
	},

	renderUsage: function(d) {
		if (!d || d.ok !== true)
			return E('div', { 'class': 'cbi-section' }, [
				E('h3', {}, [ _('流量账本') ]),
				E('p', { 'class': 'cbi-muted' }, [ _('尚无可用的用量记录') ])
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
				_('按客户端累计（下行 / 上行），数据来自 SQM 硬件快照，保存在 /tmp/run/zte-ops（内存）')
			]),
			E('table', { 'class': 'table' }, [
				E('thead', {}, E('tr', {}, [
					E('th', {}, [ _('MAC') ]),
					E('th', {}, [ _('今日 下行/上行') ]),
					E('th', {}, [ _('本月 下行/上行') ]),
					E('th', {}, [ _('热门应用') ])
				])),
				E('tbody', {}, rows.length ? rows :
					E('tr', {}, [ E('td', { 'colspan': '4', 'class': 'cbi-muted' }, [ _('暂无用量的记录') ]) ]))
			])
		]);
	},

	renderFiber: function(d) {
		if (!d || d.ok !== true)
			return E('div', { 'class': 'cbi-value' }, [
				E('div', { 'class': 'cbi-value-field' }, [ _('尚无可用的光功率采样') ])
			]);
		var last = d.last;
		var t = d.thresholds || {};
		var alerts = (d.alerts || []).map(function(a) {
			return a.metric + '=' + a.value + ' @ ' + fmtTs(a.ts);
		}).join('; ');
		return E('div', {}, [
			E('p', { 'class': 'cbi-muted' }, [
				last ? ('Rx ' + last.rx + ' dBm · Tx ' + last.tx + ' dBm · ' +
					_('温度') + ' ' + last.temp + ' °C · ' +
					_('偏置') + ' ' + last.bias + ' mA · ' +
					_('采样时间') + ' ' + fmtTs(last.ts))
				     : _('尚无有效 DDM 采样'),
				t ? E('span', {}, [ '  ' + _('阈值') + ': Rx≥' + t.rx_min_dbm +
						    ', Tx ' + t.tx_min_dbm + '..' + t.tx_max_dbm +
						    ', T≤' + t.temp_max_c ]) : ''
			]),
			alerts ? E('p', { 'class': 'alert-message warning' }, [ _('最近告警') + '：' + alerts ]) : null
		]);
	},

	renderPolicy: function(d) {
		if (!d || d.ok !== true)
			return E('div', {}, [ E('p', { 'class': 'cbi-muted' }, [ _('无法读取自动策略状态') ]) ]);
		var rows = (d.entries || []).map(function(e) {
			var kind = e.kind === 'q' ? _('未准入隔离')
				 : e.kind === 'r' ? _('规则命中处置')
				 : _('月度配额');
			return E('tr', {}, [
				E('td', {}, [ kind ]),
				E('td', {}, [ e.mac ]),
				E('td', {}, [ e.section ]),
				E('td', {}, [ e.until ? fmtTs(e.until) : _('直到设备获授权') ]),
				E('td', { 'class': 'cbi-muted' }, [ e.ref || '-' ])
			]);
		});
		var btn = E('button', {
			'class': 'cbi-button cbi-button-apply',
			'click': ui.createHandlerFn(this, function() {
				return this.runJson([ 'policy', 'tick', '--json' ]).then(function(r) {
					if (!r || r.ok !== true)
						ui.addNotification(null, E('p', {}, [
							_('策略巡检失败：') + ((r && r.error) || '-') ]), 'danger');
					else
						ui.addNotification(null, E('p', {}, [
							_('策略巡检完成，变更 ') + (r.changes || 0) + ' 项' ]), 'notice');
					window.location.reload();
				});
			})
		}, [ _('立即巡检一次') ]);

		return E('div', {}, [
			E('p', { 'class': 'cbi-muted' }, [
				_('自动策略目前') + '：' + (d.enabled ? _('已开启') : _('已关闭（默认关闭）')) +
				'。' + _('开启方式：/etc/config/zte_ops 中 policy 段 enabled=1；它会把未准入设备、命中审计规则的客户端与超额配额客户端的限制写入 SQM mac_policy（zops_* 段）。')
			]),
			E('p', {}, [ btn ]),
			E('table', { 'class': 'table' }, [
				E('thead', {}, E('tr', {}, [
					E('th', {}, [ _('类型') ]),
					E('th', {}, [ _('MAC') ]),
					E('th', {}, [ _('SQM 段') ]),
					E('th', {}, [ _('有效期至') ]),
					E('th', {}, [ _('来源') ])
				])),
				E('tbody', {}, rows.length ? rows :
					E('tr', {}, [ E('td', { 'colspan': '5', 'class': 'cbi-muted' }, [ _('当前没有自动策略条目') ]) ]))
			])
		]);
	},

	renderBundle: function() {
		var out = E('pre', { 'class': 'cbi-muted', 'style': 'white-space:pre-wrap;' }, [ '' ]);
		var btn = E('button', {
			'class': 'cbi-button cbi-button-neutral',
			'click': ui.createHandlerFn(this, function() {
				var self = this;
				return fs.exec(self.TOOL, [ 'bundle' ]).then(function(res) {
					out.textContent = (res && (res.stdout || res.stderr)) ? String(res.stdout || res.stderr).trim() : '';
					if (res && res.code !== 0)
						ui.addNotification(null, E('p', {}, [ _('生成诊断包失败') ]), 'danger');
				}).catch(function(err) {
					out.textContent = String(err && err.message ? err.message : err);
				});
			})
		}, [ _('生成诊断包') ]);

		return E('div', {}, [
			E('p', { 'class': 'cbi-muted' }, [
				_('把 NPU 流表、审计指标、SQM/NPU/光链路状态、日志与脱敏后的配置打包到 /tmp/zte-ops-bundle.tar.gz（不会自动上传）。')
			]),
			E('p', {}, [ btn ]),
			out
		]);
	},

	render: function(data) {
		return E('div', { 'class': 'cbi-map' }, [
			E('h2', {}, [ _('ZWRT 运维工具') ]),
			E('div', { 'class': 'cbi-map-descr' }, [
				_('NPU 加速诊断、每终端流量账本、PON 光链路健康、自动策略闭环与一键诊断包。')
			]),
			E('div', { 'class': 'cbi-section' }, [
				E('h3', {}, [ _('加速诊断 (NPU 流表 + conntrack)') ]),
				this.renderFlow(data[0])
			]),
			E('div', { 'class': 'cbi-section' }, [
				E('h3', {}, [ _('流量账本') ]),
				this.renderUsage(data[1])
			]),
			E('div', { 'class': 'cbi-section' }, [
				E('h3', {}, [ _('光链路健康') ]),
				this.renderFiber(data[2])
			]),
			E('div', { 'class': 'cbi-section' }, [
				E('h3', {}, [ _('自动策略闭环') ]),
				this.renderPolicy(data[3])
			]),
			E('div', { 'class': 'cbi-section' }, [
				E('h3', {}, [ _('诊断包') ]),
				this.renderBundle.call(this)
			])
		]);
	}
});
