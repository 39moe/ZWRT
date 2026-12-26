/*
 * IPv6 path MTU console.
 *
 * The MTU that the PPPoE setup applies by default was measured on one
 * link and then used for every deployment. Where the provider clamps the
 * path, that value is too large and the failure is silent: long TCP
 * segments are dropped and the transfer only recovers when the
 * retransmission timer fires. An operator who cannot see the boundary has
 * no way of telling a slow peer from a broken path.
 *
 * This page measures the real path MTU for the logical WAN uplinks and
 * offers to apply it. The measurement runs through /usr/sbin/zte-ip6-mtu,
 * which sends ICMPv6 echo probes with IPV6_DONTFRAG bound to the uplink
 * device. Nothing is changed until the operator confirms, and a value
 * that was not actually measured is never applied.
 */

'use strict';
'require view';
'require dom';
'require fs';
'require ui';
'require uci';
'require poll';
'require network';

return view.extend({

	handleSaveApply: null,
	handleSave: null,
	handleReset: null,

	TOOL: '/usr/sbin/zte-ip6-mtu',
	CFG: 'zte_ip6_mtu',
	MAX_TARGETS: 4,

	/*
	 * Only UCI logical WAN interfaces are eligible: kernel devices such as
	 * br-lan must never be passed to --iface (that would write a nonexistent
	 * network.br-lan.mtu and fail on ifdown).  A dynamic IPv6 interface
	 * returned by network.getWAN6Networks() on PPPoE dual-stack links
	 * (e.g. wan_6) is mapped to the static UCI interface it belongs to.
	 */
	collectTargets: function(runtime) {
		var self = this;
		var byName = {};
		var order = [];
		var runtimeNames = {};

		(uci.sections('network', 'interface') || []).forEach(function(s) {
			var name = s['.name'];
			if (!name || /^(lan|loopback)$/i.test(name))
				return;
			var proto = s.proto || '';
			var isWan = /wan/i.test(name) || proto === 'pppoe' ||
				proto === 'dhcpv6' || proto === 'dhcp' ||
				s.defaultroute === '1';
			if (!isWan)
				return;
			byName[name] = {
				name: name,
				device: s.device || '',
				proto: proto,
				mtu: 0,
				address: '',
				dynamic6: ''
			};
			order.push(name);
		});

		(runtime || []).forEach(function(p) {
			var name = p.getName && p.getName();
			if (!name || runtimeNames[name])
				return;
			runtimeNames[name] = true;

			var l3 = p.getL3Device && p.getL3Device();
			var devname = l3 ? l3.getName() : '';
			var addrs = [];
			try { addrs = l3 ? l3.getIP6Addrs() : []; }
			catch (e) { addrs = []; }
			var addr = self.firstGlobal(addrs);

			var target = name;
			if (!byName[target]) {
				var base = name.replace(/_6$/, '');
				if (base !== name && byName[base])
					target = base;
			}
			if (!byName[target]) {
				if (!/wan/i.test(name))
					return;
				byName[name] = {
					name: name,
					device: '',
					proto: p.getProtocol ? p.getProtocol() : '',
					mtu: 0,
					address: '',
					dynamic6: ''
				};
				order.push(name);
				target = name;
			}
			var t = byName[target];
			if (devname)
				t.device = devname;
			if (!t.proto && p.getProtocol && p.getProtocol())
				t.proto = p.getProtocol();
			if (!t.mtu && l3 && l3.getMTU && l3.getMTU())
				t.mtu = l3.getMTU();
			if (addr && !t.address)
				t.address = addr;
			if (target !== name)
				t.dynamic6 = name;
		});

		return order.map(function(name) {
			return byName[name];
		}).filter(function(t) {
			return t && t.name !== 'lan' && t.device !== 'br-lan';
		});
	},

	firstGlobal: function(addrs) {
		var list = (addrs || []).map(function(a) {
			var addr = (typeof a === 'string') ? a : ((a && (a[1] || a.address)) || '');
			return addr.split('/')[0];
		}).filter(function(addr) {
			return addr && addr.indexOf('fe80:') !== 0 && addr.indexOf('::') !== 0;
		});
		return list[0] || '';
	},

	/* Probe one logical interface through the command line tool. */
	probeOne: function(iface) {
		var self = this;

		return fs.exec(self.TOOL, [ 'probe', '--json', '--iface', iface ]).then(function(res) {
			var out = null;

			if (res && res.code === 0) {
				try { out = JSON.parse(res.stdout || '{}'); }
				catch (e) { out = null; }
			}
			if (!out || out.ok !== true) {
				return {
					iface: iface,
					ok: false,
					error: (res && res.stderr && String(res.stderr).trim()) ||
						_('the path did not answer')
				};
			}
			return out;
		}).catch(function(err) {
			return {
				iface: iface,
				ok: false,
				error: (err && err.message) ? err.message : String(err)
			};
		});
	},

	render: function() {
		var self = this;

		return Promise.all([
			uci.load('network'),
			uci.load(this.CFG),
			network.getWAN6Networks()
		]).then(function(res) {
			return self.renderContent(self.collectTargets(res[2]));
		});
	},

	renderContent: function(targets) {
		var self = this;
		var ro = (typeof L !== 'undefined' && typeof L.hasViewPermission === 'function' &&
			L.hasViewPermission() === false);
		var targetList = uci.get(this.CFG, 'global', 'target') || [];
		if (!Array.isArray(targetList))
			targetList = [ targetList ];

		var targetInputs = [];
		for (var i = 0; i < self.MAX_TARGETS; i++) {
			targetInputs.push(E('input', {
				'type': 'text',
				'class': 'cbi-input-text',
				'data-target-idx': String(i),
				'placeholder': '2001:db8::1',
				'value': targetList[i] || ''
			}));
		}
		var timeout = Number(uci.get(this.CFG, 'global', 'timeout')) || 5;
		var timeoutInput = E('input', {
			'type': 'number',
			'min': '1',
			'max': '12',
			'class': 'cbi-input-text',
			'value': String(Math.min(12, Math.max(1, timeout)))
		});
		var cfgNote = E('div', { 'class': 'cbi-value-description' }, [ '' ]);

		return E('div', { 'class': 'cbi-map' }, [
			E('div', { 'class': 'cbi-map-descr' }, [
				E('h2', {}, [ _('IPv6 path MTU') ]),
				E('p', { 'class': 'cbi-muted' }, [
					_('The MTU applied by the PPPoE setup was measured on a single link and is used for every deployment. Where the provider clamps the path the value is too large, long segments are dropped and transfers stall until the retransmission timer fires. Measure the real path MTU here and apply it.')
				])
			]),
			E('div', { 'class': 'cbi-section' }, [
				E('h3', {}, [ _('WAN uplink interfaces') ]),
				E('div', { 'class': 'cbi-section-descr' }, [
					_('Only UCI logical WAN interfaces are listed; LAN bridges are never modified. Dynamic IPv6 companion interfaces (for example wan_6) are mapped to the static interface they belong to.')
				]),
				E('div', { 'class': 'cbi-section-node' }, [
					E('table', { 'class': 'table' }, [
						E('thead', {}, E('tr', {}, [
							E('th', {}, [ _('Logical interface') ]),
							E('th', {}, [ _('Device / proto') ]),
							E('th', {}, [ _('Global IPv6 address') ]),
							E('th', {}, [ _('Current MTU') ]),
							E('th', {}, [ _('Measured path MTU') ]),
							E('th', {}, [ _('Method') ]),
							E('th', { 'style': 'text-align:right;' }, [ _('Actions') ])
						])),
						E('tbody', {}, targets.map(function(t) {
							return E('tr', { 'data-iface': t.name }, [
								E('td', {}, [ E('strong', {}, [ t.name ]) ]),
								E('td', {}, [
									(t.device || '-') + ' / ' + (t.proto || '-'),
									t.dynamic6 ? E('div', { 'class': 'cbi-muted' }, [
										_('Dynamic IPv6 interface: %s').format(t.dynamic6)
									]) : null
								]),
								E('td', { 'class': 'cbi-value-field' }, [ t.address || '-' ]),
								E('td', {}, [ String(t.mtu || '-') ]),
								E('td', { 'class': 'cbi-value-field zac-measured' }, [ '-' ]),
								E('td', { 'class': 'cbi-value-field zac-method' }, [ '-' ]),
								E('td', { 'style': 'text-align:right;white-space:nowrap;' }, ro ? [
									E('span', { 'class': 'cbi-muted' }, [ _('Read-only account') ])
								] : [
									E('button', {
										'type': 'button',
										'class': 'cbi-button cbi-button-neutral zac-probe',
										'click': function(ev) {
											ev.preventDefault();
											self.probeRow(t, ev.target);
										}
									}, [ _('Measure') ]),
									E('button', {
										'type': 'button',
										'class': 'cbi-button cbi-button-apply zac-apply',
										'style': 'display:none;margin-left:6px;',
										'click': function(ev) {
											ev.preventDefault();
											self.applyRow(t, ev.target);
										}
									}, [ _('Apply') ])
								])
							]);
						}))
					]),
					targets.length ? null : E('div', { 'class': 'cbi-muted' }, [ _('No logical WAN interface was found.') ])
				])
			]),
			E('div', { 'class': 'cbi-section' }, [
				E('h3', {}, [ _('Probe targets') ]),
				E('div', { 'class': 'cbi-section-descr' }, [
					_('Enter up to four reachable IPv6 literals used as ICMPv6 echo probe endpoints. No target is built in.')
				]),
				E('div', { 'class': 'cbi-section-node' }, [
					E('div', { 'class': 'cbi-value' }, [
						E('label', { 'class': 'cbi-value-title' }, [ _('IPv6 targets') ]),
						E('div', { 'class': 'cbi-value-field' },
							targetInputs.map(function(inp) {
								return E('div', { 'style': 'margin-bottom:4px;' }, [ inp ]);
							}))
					]),
					E('div', { 'class': 'cbi-value' }, [
						E('label', { 'class': 'cbi-value-title' }, [ _('Total probe timeout (seconds)') ]),
						E('div', { 'class': 'cbi-value-field' }, [ timeoutInput ])
					]),
					ro ? E('p', { 'class': 'cbi-muted' }, [ _('Read-only account: write actions are hidden.') ]) :
						E('div', { 'class': 'cbi-value' }, [
							E('button', {
								'type': 'button',
								'class': 'cbi-button cbi-button-apply',
								'click': function(ev) {
									ev.preventDefault();
									self.saveConfig(targetInputs, timeoutInput, cfgNote);
								}
							}, [ _('Save probe settings') ]),
							cfgNote
						])
				])
			]),
			E('div', { 'class': 'cbi-section' }, [
				E('h3', {}, [ _('Measurement notes') ]),
				E('ul', { 'class': 'cbi-muted' }, [
					E('li', {}, [ _('ICMPv6 echo probes with IPV6_DONTFRAG are sent on the selected uplink to measure the real path MTU.') ]),
					E('li', {}, [ _('The measurement is skipped when the path does not answer; the current MTU is then left in place rather than guessed.') ]),
					E('li', {}, [ _('PPPoE adds 8 bytes of encapsulation; native IPoE/DHCPv6 links use the measured value without that overhead.') ]),
					E('li', {}, [ _('Applying a value restarts the link, so the connection drops for a few seconds.') ])
				])
			])
		]);
	},

	saveConfig: function(targetInputs, timeoutInput, note) {
		var self = this;
		var targets = [];

		targetInputs.forEach(function(inp) {
			var v = String(inp.value || '').trim();
			if (!v)
				return;
			if (!/^[0-9a-fA-F:]+$/.test(v) || v.indexOf(':') < 0) {
				note.textContent = _('Invalid IPv6 target: ') + v;
				targets = null;
			} else if (targets) {
				targets.push(v);
			}
		});
		if (!targets)
			return;

		var t = Number(timeoutInput.value);
		if (!isFinite(t) || t < 1 || t > 12) {
			note.textContent = _('Timeout must be between 1 and 12 seconds.');
			return;
		}

		/* OpenWrt 25.12 L.uci has no delete_values()/commit():
		 * passing an array to set() replaces the list, null removes the
		 * option, and save()/apply() perform the rpcd commit. */
		uci.set(self.CFG, 'global', 'target', targets.length ? targets : null);
		uci.set(self.CFG, 'global', 'timeout', String(Math.floor(t)));
		return uci.save().then(function() {
			return uci.apply();
		}).then(function() {
			note.textContent = _('Probe settings saved.');
		}).catch(function(err) {
			note.textContent = String(err && err.message ? err.message : err);
		});
	},

	/* Probe one row and fill in the result. */
	probeRow: function(target, btn) {
		var self = this;
		var row = btn.closest('tr');
		var measured = row.querySelector('.zac-measured');
		var method = row.querySelector('.zac-method');
		var apply = row.querySelector('.zac-apply');

		btn.disabled = true;
		var label = btn.textContent;
		btn.textContent = _('Measuring…');
		measured.textContent = _('measuring…');
		method.textContent = '-';
		apply.style.display = 'none';

		this.probeOne(target.name).then(function(res) {
			btn.disabled = false;
			btn.textContent = label;

			if (!res || res.ok !== true) {
				measured.textContent = '-';
				ui.addNotification(null, E('p', {}, [
					E('strong', {}, [ _('The path MTU could not be measured.') ]),
					E('div', {}, [ (res && res.error) ? res.error : _('The path did not answer.') ])
				]), 'warning');
				return;
			}

			var found = Number(res.kernel_mtu) || 0;
			var uciValue = Number(res.uci_mtu) || 0;
			var current = Number(res.current_mtu) || 0;

			measured.textContent = String(found);
			method.textContent = res.method || '-';

			/* Use the backend's proto-aware UCI value (includes PPPoE
			 * overhead only when the logical interface uses pppoe). */
			if (found > 0 && uciValue > 0 && found !== current && Number(res.measured) === 1) {
				apply.setAttribute('data-value', String(found));
				apply.setAttribute('data-uci-value', String(uciValue));
				apply.style.display = '';
			}
			else {
				apply.style.display = 'none';
			}
		});
	},

	/* Apply a measured value to the logical WAN interface. */
	applyRow: function(target, btn) {
		var value = Number(btn.getAttribute('data-uci-value')) || 0;
		var kernelValue = Number(btn.getAttribute('data-value')) || 0;

		if (!value || !kernelValue)
			return;

		btn.disabled = true;
		btn.textContent = _('Applying…');

		fs.exec(this.TOOL, [ 'apply', '--iface', target.name, '--value', String(value) ]).then(function(res) {
			btn.disabled = false;
			btn.textContent = _('Apply');

			if (res && res.code !== 0) {
				ui.addNotification(null, E('p', {}, [
					E('strong', {}, [ _('The MTU could not be applied.') ]),
					E('div', {}, [ (res.stderr || res.stdout || '').trim() ])
				]), 'danger');
				return;
			}

			ui.addNotification(null, E('p', {}, [
				E('strong', {}, [ _('The path MTU was applied.') ]),
				E('div', {}, [ _('The link was restarted with an MTU of %d bytes.').format(kernelValue) ])
			]), 'notice');

			window.setTimeout(function() {
				window.location.reload();
			}, 4000);
		}).catch(function(err) {
			btn.disabled = false;
			btn.textContent = _('Apply');
			ui.addNotification(null, E('p', {}, [
				E('strong', {}, [ _('The MTU could not be applied.') ]),
				E('div', {}, [ (err && err.message) ? err.message : String(err) ])
			]), 'danger');
		});
	}

});
