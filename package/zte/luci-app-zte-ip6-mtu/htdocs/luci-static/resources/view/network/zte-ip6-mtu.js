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
 * This page measures the real path MTU for the uplinks and offers to
 * apply it. The measurement runs through /usr/sbin/zte-ip6-mtu, which
 * prefers a TCP handshake with a reduced MSS because ICMPv6 echo is
 * filtered by a large share of upstream networks.
 *
 * Nothing is changed until the operator confirms, and a value that was
 * not actually measured is never applied.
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

	/*
	 * Which interfaces carry a global IPv6 address and are worth probing.
	 *
	 * The device list comes from the network state, which is filled by
	 * the getNetworkDevices call, so it reflects what the kernel really
	 * has rather than what the configuration asks for.
	 */
	collectTargets: function(devs) {
		var targets = [];

		if (!Array.isArray(devs))
			devs = [];

		devs.forEach(function(dev) {
			var name = dev.getName();
			if (!name || name === 'lo')
				return;

			/*
			 * The device exposes its addresses through getIP6Addrs(),
			 * which returns the addresses as strings with the prefix
			 * length appended.
			 */
			var addrs = [];
			try {
				addrs = dev.getIP6Addrs ? dev.getIP6Addrs() : [];
			} catch (e) {
				addrs = [];
			}

			var global = (addrs || []).map(function(a) {
				var addr = (typeof a === 'string') ? a : ((a && (a[1] || a.address)) || '');
				/* the entry carries the prefix length, drop it */
				return addr.split('/')[0];
			}).filter(function(addr) {
				return addr && addr.indexOf('fe80:') !== 0 && addr.indexOf('::') !== 0;
			});

			if (!global.length)
				return;

			var mtu = 0;
			try {
				mtu = dev.getMTU() || 0;
			} catch (e) {
				mtu = 0;
			}

			targets.push({
				name: name,
				mtu: mtu,
				address: global[0] || ''
			});
		});

		return targets;
	},

	/* Probe one interface through the command line tool. */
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

		/*
		 * The device list arrives asynchronously, so the page is
		 * rendered once the network state is in place.
		 */
		return Promise.resolve(network.getDevices()).then(function(devs) {
			return self.renderContent(self.collectTargets(devs));
		});
	},

	renderContent: function(targets) {
		var self = this;
		var ro = (typeof L !== 'undefined' && typeof L.hasViewPermission === 'function' &&
			L.hasViewPermission() === false);

		return E('div', { 'class': 'cbi-map' }, [
			E('div', { 'class': 'cbi-map-descr' }, [
				E('h2', {}, [ _('IPv6 path MTU') ]),
				E('p', { 'class': 'cbi-muted' }, [
					_('The MTU applied by the PPPoE setup was measured on a single link and is used for every deployment. Where the provider clamps the path the value is too large, long segments are dropped and transfers stall until the retransmission timer fires. Measure the real path MTU here and apply it.')
				])
			]),
			E('div', { 'class': 'cbi-section' }, [
				E('h3', {}, [ _('Uplink interfaces') ]),
				E('div', { 'class': 'cbi-section-descr' }, [
					_('Only interfaces that carry a global IPv6 address are listed.')
				]),
				E('div', { 'class': 'cbi-section-node' }, [
					E('table', { 'class': 'table' }, [
						E('thead', {}, E('tr', {}, [
							E('th', {}, [ _('Interface') ]),
							E('th', {}, [ _('Global IPv6 address') ]),
							E('th', {}, [ _('Current MTU') ]),
							E('th', {}, [ _('Measured path MTU') ]),
							E('th', {}, [ _('Method') ]),
							E('th', { 'style': 'text-align:right;' }, [ _('Actions') ])
						])),
						E('tbody', {}, targets.map(function(t) {
							return E('tr', { 'data-iface': t.name }, [
								E('td', {}, [ E('strong', {}, [ t.name ]) ]),
								E('td', { 'class': 'cbi-value-field' }, [ t.address || '-' ]),
								E('td', {}, [ String(t.mtu || '-') ]),
								E('td', { 'class': 'cbi-value-field zac-measured' }, [ '-' ]),
								E('td', { 'class': 'cbi-value-field zac-method' }, [ '-' ]),
								E('td', { 'style': 'text-align:right;white-space:nowrap;' }, ro ? [
									E('span', { 'class': 'cbi-muted' }, [ _('Read-only account') ])
								] : [
									E('button', {
										'class': 'cbi-button cbi-button-neutral zac-probe',
										'click': function(ev) {
											ev.preventDefault();
											self.probeRow(t, ev.target);
										}
									}, [ _('Measure') ]),
									E('button', {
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
					targets.length ? null : E('div', { 'class': 'cbi-muted' }, [ _('No interface with a global IPv6 address was found.') ])
				])
			]),
			E('div', { 'class': 'cbi-section' }, [
				E('h3', {}, [ _('Measurement notes') ]),
				E('ul', { 'class': 'cbi-muted' }, [
					E('li', {}, [ _('A TCP handshake with a reduced MSS is used, because ICMPv6 echo is filtered by many upstream networks.') ]),
					E('li', {}, [ _('The measurement is skipped when the path does not answer; the current MTU is then left in place rather than guessed.') ]),
					E('li', {}, [ _('Applying a value restarts the link, so the connection drops for a few seconds.') ])
				])
			])
		]);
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
			var current = Number(res.current_mtu) || 0;

			measured.textContent = String(found);
			method.textContent = res.method || '-';

			if (found > 0 && found !== current && Number(res.measured) === 1) {
				apply.style.display = '';
				apply.setAttribute('data-value', String(found));
			}
			else {
				apply.style.display = 'none';
			}
		});
	},

	/* Apply a measured value. */
	applyRow: function(target, btn) {
		var self = this;
		var value = Number(btn.getAttribute('data-value')) || 0;

		if (!value)
			return;

		btn.disabled = true;
		btn.textContent = _('Applying…');

		/* The tool takes the on-wire value, which is the kernel MTU
		 * plus the PPPoE header. */
		fs.exec(self.TOOL, [ 'apply', '--iface', target.name, '--value', String(value + 8) ]).then(function(res) {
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
				E('div', {}, [ _('The link was restarted with an MTU of %d bytes.').format(value) ])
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
