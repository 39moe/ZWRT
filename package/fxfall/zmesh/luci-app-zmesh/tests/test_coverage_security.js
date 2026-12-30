'use strict';
/* Adversarial / hardening test suite for 802.11s SNR telemetry & rendering. */
const assert = require('assert');
const path = require('path');
const { loadModule, loadPo } = require('./load_luci');
const tr = loadPo();

const SRC = path.join(__dirname, '..', 'htdocs', 'luci-static', 'resources', 'zmesh');
const data = require('./fixture_gen').buildFixture();
const _ = (s) => tr[String(s)] || String(s);

const signal_ie = loadModule(path.join(SRC, 'signal_ie.js'), { _ });
const floorplan = loadModule(path.join(SRC, 'floorplan.js'), { _ });
const plan = floorplan.getTemplate(data.planId);

let passed = 0, failed = 0;
function test(name, fn) {
	try { fn(); console.log('PASS', name); passed++; }
	catch (e) { console.error('FAIL', name, '-', e.message); failed++; }
}
function clone(o) { return JSON.parse(JSON.stringify(o)); }

/* Simple DOM stub that records textContent and attributes without parsing HTML. */
function domStub() {
	const nodes = [];
	const doc = {
		createElementNS: (ns, tag) => {
			const n = {
				tag, attrs: {}, children: [], textContent: '',
				setAttribute(k, v) { this.attrs[k] = String(v); },
				getAttribute(k) { return this.attrs[k] || null; },
				get childNodes() { return this.children; },
				appendChild(c) { this.children.push(c); return c; }
			};
			nodes.push(n);
			return n;
		},
		createElement: (tag) => {
			const el = doc.createElementNS('', tag);
			if (tag === 'canvas') {
				el.getContext = () => ({
					createImageData: (w, h) => ({ data: new Uint8ClampedArray(w * h * 4) }),
					putImageData: () => {}
				});
				el.toDataURL = () => 'data:image/png;base64,STUB';
			}
			return el;
		}
	};
	return { doc, nodes };
}

test('rejects non-octet byte array elements without throwing', () => {
	for (const bad of [
		[221, NaN, 0],
		[221, -1, 0],
		[221, 300, 0],
		[221, 1.5, 0],
		[221, 'dd', 0],
		[221, null, 0],
		[221, undefined, 0]
	]) {
		const rep = signal_ie.parseIeBlob(bad);
		assert.strictEqual(rep.ok, false);
		assert.strictEqual(rep.reason, 'malformed_hex');
	}
});

test('accepts Uint8Array and ArrayBuffer inputs', () => {
	const sample = data.nodes[0].ies;
	const bytes = signal_ie.hexToBytes(sample);
	const u8 = new Uint8Array(bytes);
	const ab = u8.buffer.slice(0);
	const r1 = signal_ie.parseIeBlob(u8);
	const r2 = signal_ie.parseIeBlob(ab);
	assert.strictEqual(r1.assoc.length, r2.assoc.length);
	assert(r1.assoc.length > 0);
});

test('rejects oversized blobs', () => {
	const rep = signal_ie.parseIeBlob(new Uint8Array(16385));
	assert.strictEqual(rep.ok, false);
	assert.strictEqual(rep.reason, 'blob_too_large');
});

test('ignores third-party vendor IEs that happen to carry type 0x41', () => {
	const blob = [221, 10, 0xaa, 0xbb, 0xcc, 0x41, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00];
	const rep = signal_ie.parseIeBlob(blob);
	assert.strictEqual(rep.ok, true);
	assert.strictEqual(rep.rejected.length, 0, 'no false rejection');
	assert.strictEqual(rep.assoc.length, 0);
});

test('prototype-chain power_level cannot produce NaN power', () => {
	for (const lv of ['constructor', 'toString', '__proto__', 'valueOf']) {
		const p = signal_ie.radioPowerDb({ txpower: 0, power_level: lv, cfg_txpower: 12 });
		assert.strictEqual(p, 12, 'fallback to cfg_txpower for ' + lv);
	}
	const none = signal_ie.radioPowerDb({ txpower: 0, power_level: 'constructor' });
	assert.strictEqual(none, null);
});

test('inherited placement keys cannot poison distance or power calibration', () => {
	const nodes = clone(data.nodes).slice(0, 1);
	const placements = Object.create(null);
	Object.assign(placements, data.placements);
	const tel = signal_ie.collectTelemetry(nodes, placements, plan);
	const tel2 = signal_ie.collectTelemetry(nodes, {}, plan);
	assert.strictEqual(tel2.sources.length, 0, 'no placements -> no sources');
	/* __proto__ / constructor keys in an ordinary object must be ignored */
	const poisoned = Object.assign({}, data.placements);
	Object.defineProperty(poisoned, '__proto__', { value: { x: 1e9, y: 1e9 }, enumerable: true, configurable: true });
	poisoned.constructor = { x: 1e9, y: 1e9 };
	const tel3 = signal_ie.collectTelemetry(nodes, poisoned, plan);
	assert.strictEqual(tel3.sources.length, tel.sources.length);
	assert.strictEqual(tel3.sources[0].power, tel.sources[0].power);
	assert(Number.isFinite(tel3.sources[0].power));
});

test('median ignores NaN values', () => {
	const v = signal_ie.calibratePower([
		{ snr: 20, noise: -95, loss: 90 },
		{ snr: NaN, noise: NaN, loss: NaN },
		{ snr: 22, noise: -95, loss: 90 }
	], 20);
	assert(Number.isFinite(v.power));
});

test('client IE with mismatched MAC is not bound to that client', () => {
	const nodes = clone(data.nodes).slice(0, 1);
	const c = nodes[0].clients[0];
	const origMac = c.mac;
	/* Replace node-level IE map with none; put a foreign-MAC IE on the client. */
	delete nodes[0].ies;
	delete nodes[0].mesh_links;
	assert.strictEqual(c.mac, origMac);
	c.ies = data.nodes[0].ies;
	const tel = signal_ie.collectTelemetry(nodes, data.placements, plan);
	const item = tel.sources.find((s) => s.key === nodes[0].__topoNodeKey);
	assert.strictEqual(item.source, 'tx_power_fallback', 'foreign IE ignored');
	assert.strictEqual(item.snrSamples, 0, 'no assoc samples from foreign IE');
});

test('malformed client/link IEs are accounted in stats', () => {
	const nodes = clone(data.nodes).slice(0, 1);
	nodes[0].clients[0].ies = 'zzzz';
	nodes[0].mesh_links[0].ies = 'bad_hex';
	const tel = signal_ie.collectTelemetry(nodes, data.placements, plan);
	assert(tel.stats.malformedBlobs >= 2, 'both blobs counted, got ' + tel.stats.malformedBlobs);
});

test('link SNR change invalidates coverage overlay signature', () => {
	const dom1 = domStub();
	global.document = dom1.doc;
	const coverage = loadModule(path.join(SRC, 'coverage.js'), {
		_, window: { localStorage: { getItem: () => '1', setItem: () => {} } },
		signal_ie, floorplan
	});
	const nodesA = clone(data.nodes);
	const nodesB = clone(data.nodes);
	/* Change a mesh link IE SNR without changing node-level IE calibration. */
	const link = nodesB[0].mesh_links[0];
	const rep = signal_ie.parseIeBlob(link.ies);
	if (rep.mesh.length) {
		const bytes = signal_ie.hexToBytes(link.ies);
		/* locate SNR octet of first Signal Strength record and shift by -3 */
		for (let p = 0; p < bytes.length - 2; p++) {
			if (bytes[p] === 221 && bytes[p + 1] >= 6 &&
			    bytes[p + 2] === 0x02 && bytes[p + 3] === 0x5a && bytes[p + 4] === 0x4d &&
			    bytes[p + 5] === 0x42) {
				const snrOff = p + 2 + 6 + 8;
				bytes[snrOff] = Math.max(0, bytes[snrOff] - 3);
				break;
			}
		}
		link.ies = bytes.map((b) => (b < 16 ? '0' : '') + b.toString(16)).join('');
	}
	const a = coverage.prepare(plan, nodesA, data.placements);
	const b = coverage.prepare(plan, nodesB, data.placements);
	assert.notStrictEqual(a.sig, b.sig, 'signature must include link SNR');
	assert.strictEqual(a.heat.childNodes[0].attrs.href, b.heat.childNodes[0].attrs.href,
		'heat PNG cache reused on link-only change');
	assert.strictEqual(a.links.children.length, b.links.children.length);
});

test('room mw / planPpm change invalidates heat signature', () => {
	const coverage = loadModule(path.join(SRC, 'coverage.js'), {
		_, window: { localStorage: { getItem: () => '1', setItem: () => {} } },
		signal_ie, floorplan
	});
	const p2 = clone(plan);
	p2.rooms[0].mw = (p2.rooms[0].mw || 4) + 2;
	const sig1 = coverage.signature(plan, data.nodes, data.placements, false);
	const sig2 = coverage.signature(p2, data.nodes, data.placements, false);
	assert.notStrictEqual(sig1, sig2, 'ppm/mw must be in heat signature');
});

test('link overlay tooltip is translated and never emits negative fallback SNR', () => {
	const dom = domStub();
	global.document = dom.doc;
	const coverage = loadModule(path.join(SRC, 'coverage.js'), {
		_, window: { localStorage: { getItem: () => '1', setItem: () => {} } },
		signal_ie, floorplan
	});
	const tel = signal_ie.collectTelemetry(data.nodes, data.placements, plan);
	const overlay = coverage.prepare(plan, data.nodes, data.placements);
	const titles = dom.nodes.filter((n) => n.tag === 'title').map((n) => n.textContent);
	assert(titles.some((t) => t.includes('信号强度 IE')), 'translated Source IE; titles=' + JSON.stringify(titles.slice(0, 4)));
	assert(titles.some((t) => t.includes('功率回退')), 'translated fallback');
	assert(!titles.some((t) => t.includes('Excellent') || t.includes('power fallback')), 'no English leak');
	overlay.linkRecords.forEach((l) => {
		if (l.snr === null) assert(l.fallbackPower === null || l.fallbackPower >= 1);
	});
});

test('hostile node key cannot inject markup through link overlay', () => {
	const dom = domStub();
	global.document = dom.doc;
	const coverage = loadModule(path.join(SRC, 'coverage.js'), {
		_, window: { localStorage: { getItem: () => '1', setItem: () => {} } },
		signal_ie, floorplan
	});
	const evil = '<img src=x onerror=alert(1)>';
	const nodes = clone(data.nodes).slice(0, 1);
	nodes[0].__topoNodeKey = evil;
	const placements = Object.assign({}, data.placements);
	placements[evil] = placements[nodes[0].__topoNodeKey] || data.placements['n:mesh-r0'];
	const next = coverage.prepare(plan, nodes, placements);
	assert(next, 'coverage still renders');
	const lines = next.links.children.filter((n) => n.tag === 'line');
	assert(lines.length > 0);
	const title = lines[0].children.find((n) => n.tag === 'title');
	assert(title && title.textContent.includes(evil.slice(0, 20)), 'hostile key rendered as plain text');
	assert.strictEqual(lines[0].children.length, 1, 'no injected child element');
	assert.strictEqual(title.children.length, 0, 'title contains plain text only');
	assert(title.textContent.length <= 110, 'hostile key truncated by safeLabel');
	assert(lines[0].attrs['data-link'].startsWith(evil + '>'), 'attribute escaped by setAttribute');
});

test('many TLV chunks parse in linear time with all records retained', () => {
	const bytes = [];
	for (let chunk = 0; chunk < 60; chunk++) {
		const body = [0x02, 0x5a, 0x4d, 0x41, 0x01, 24];
		for (let i = 0; i < 24; i++)
			body.push(0x02, 0x5a, 0x4d, i, 0, 0, 196, 166, 30, 0); /* -60, -90 dBm as int8 */
		assert(body.length <= 255);
		bytes.push(221, body.length, ...body);
	}
	const t0 = Date.now();
	const rep = signal_ie.parseIeBlob(bytes);
	const dt = Date.now() - t0;
	assert.strictEqual(rep.assoc.length, 1440);
	assert(dt < 200, 'parse took ' + dt + 'ms');
});

test('bounded assocLimit keeps TLV/OUI validation and rejects malformed payloads', () => {
	const full = signal_ie.parseIeBlob(data.nodes[0].ies);
	const limited = signal_ie.parseIeBlob(data.nodes[0].ies, { assocLimit: 1, meshLimit: 0 });
	assert.strictEqual(limited.assoc.length, 1, 'first record only');
	assert.strictEqual(limited.rejected.length, full.rejected.length, 'header/record errors still counted');
	const bad = signal_ie.hexToBytes(data.nodes[3].ies);
	const rep = signal_ie.parseIeBlob(bad, { assocLimit: 1, meshLimit: 0 });
	assert(rep.rejected.length > 0, 'corrupt IE still flagged');
});

test('telemetry hard budget bounds work on pathological IE volume', () => {
	const nodes = clone(data.nodes);
	const big = [];
	for (let ch = 0; ch < 60; ch++) {
		const body = [0x02, 0x5a, 0x4d, 0x41, 0x01, 24];
		for (let i = 0; i < 24; i++)
			body.push(0x02, 0x5a, 0x4d, i, 0, 0, 196, 166, 30, 0);
		big.push(221, body.length, ...body);
	}
	const hex = big.map((b) => (b < 16 ? '0' : '') + b.toString(16)).join('');
	for (let i = 0; i < 40; i++)
		nodes[0].clients.push({ mac: '02:00:00:ff:' + (i >> 8).toString(16).padStart(2, '0') + ':' + (i & 255).toString(16).padStart(2, '0'), ies: hex });
	const tel = signal_ie.collectTelemetry(nodes, data.placements, plan);
	assert(tel.stats.limitsHit > 0, 'budget hit recorded');
	assert(tel.stats.ieBytes <= 524288 + 20000, 'IE bytes bounded: ' + tel.stats.ieBytes);
	assert(tel.sources.length > 0, 'valid coverage still produced');
});

test('signature length-prefix encoding prevents delimiter collision', () => {
	const dom = domStub();
	global.document = dom.doc;
	const coverage = loadModule(path.join(SRC, 'coverage.js'), {
		_, window: { localStorage: { getItem: () => '1', setItem: () => {} } },
		signal_ie, floorplan
	});
	const srcs = coverage.extractSources(data.nodes, data.placements, plan);
	const sig = coverage.signature(plan, [{ ...srcs[0], key: 'n|b' }], data.placements, true, []);
	assert(!sig.includes('|n|b:'), 'bare delimiter not leaked');
	assert(sig.includes('3:n|b:'), 'length-prefixed key present');
});

test('safeLabel strips bidi overrides and zero-width format characters', () => {
	const dom = domStub();
	global.document = dom.doc;
	const cov = loadModule(path.join(SRC, 'coverage.js'), {
		_, window: { localStorage: { getItem: () => '1', setItem: () => {} } },
		signal_ie, floorplan
	});
	const hostile = '主卧\u202e\u200b\u2066.exe';
	const p = { ...plan, rooms: [{ id: 'r1', x: 0, y: 0, w: 300, h: 200, mw: 4, name: hostile }] };
	const rep = cov.prepare(p, data.nodes, data.placements);
	const texts = dom.nodes.filter((n) => n.tag === 'title').map((n) => n.textContent);
	assert(texts.includes('主卧.exe'), 'bidi/zero-width stripped: ' + JSON.stringify(texts));
});

test('rendered SVG has no event-handler attrs and only PNG data URLs', () => {
	const dom = domStub();
	global.document = dom.doc;
	const cov = loadModule(path.join(SRC, 'coverage.js'), {
		_, window: { localStorage: { getItem: () => '1', setItem: () => {} } },
		signal_ie, floorplan
	});
	const rep = cov.prepare(plan, data.nodes, data.placements);
	const attrs = dom.nodes.flatMap((n) => Object.keys(n.attrs).map((k) => [k, n.attrs[k]]));
	assert(!attrs.some(([k]) => /^on/i.test(k)), 'no on* attributes');
	const hrefs = attrs.filter(([k]) => k === 'href' || k === 'xlink:href');
	assert(hrefs.length > 0 && hrefs.every(([, v]) => /^data:image\/png;base64,/.test(v)), 'PNG data URL only');
	assert(rep && rep.heat, 'render produced');
});

test('Symbol / throwing numeric inputs never crash telemetry', () => {
	const sym = Symbol('x');
	assert.strictEqual(signal_ie.radioPowerDb({ txpower: sym }), null);
	const rep = signal_ie.parseIeBlob({ assoc: [{ snr: sym, rssi: -55, noise: -90 }] });
	assert.strictEqual(rep.assoc.length, 0);
	assert(rep.rejected.length > 0, 'invalid numeric rejected');
});

test('standard nl80211 measured SNR drives coverage when private IEs are absent', () => {
	const nl = clone(data.nodes).map((n) => {
		delete n.ies;
		(n.clients || []).forEach((c) => {
			delete c.ies;
			c.assoc_snr = Math.round((c.signal - c.noise_dbm) * 10) / 10;
		});
		(n.mesh_links || []).forEach((l) => {
			delete l.ies;
			l.mesh_snr = Math.round((l.link_rssi_dbm - l.noise_dbm) * 10) / 10;
		});
		return n;
	});
	const tel = signal_ie.collectTelemetry(nl, data.placements, plan);
	assert(tel.sources.length > 0, 'coverage sources from measured SNR');
	assert(tel.sources.every((s) => s.source === signal_ie.SOURCE_NL80211), 'source tagged nl80211_snr');
	assert(tel.links.some((l) => l.source === signal_ie.SOURCE_NL80211 && l.snr > 0), 'mesh link uses measured SNR');
});

test('private Associated Stations IE takes priority over nl80211 measured SNR', () => {
	const nl = clone(data.nodes).map((n, i) => {
		n.ies = data.nodes[i].ies;
		(n.clients || []).forEach((c, ci) => {
			c.assoc_snr = Math.round((c.signal - c.noise_dbm) * 10) / 10;
			c.ies = data.nodes[i].clients[ci].ies;
		});
		return n;
	});
	const tel = signal_ie.collectTelemetry(nl, data.placements, plan);
	assert(tel.sources.length > 0, 'coverage sources produced');
	assert(tel.sources.every((s) => s.source === signal_ie.SOURCE_ASSOC), 'IE source wins');
	assert(tel.links.some((l) => l.source === signal_ie.SOURCE_SIGNAL), 'Signal Strength IE wins on links');
});

test('coverage overlay has unique gradient ids and aria semantics', () => {
	const dom = domStub();
	global.document = dom.doc;
	const cov = loadModule(path.join(SRC, 'coverage.js'), {
		_, window: { localStorage: { getItem: () => '1', setItem: () => {} } },
		signal_ie, floorplan
	});
	const a = cov.prepare(plan, data.nodes, data.placements, 'gradA');
	const b = cov.prepare(plan, data.nodes, data.placements, 'gradB');
	const gradId = (rep) => {
		const all = [];
		const walk = (n) => (n.children || []).forEach((c) => { all.push(c); walk(c); });
		walk(rep.badges);
		const grad = all.find((c) => c.tag === 'linearGradient');
		return grad && grad.attrs.id;
	};
	assert.strictEqual(gradId(a), 'gradA');
	assert.strictEqual(gradId(b), 'gradB');
	assert.strictEqual(a.heat.attrs.role, 'img');
	assert.strictEqual(a.badges.attrs.role, 'group');
	assert.strictEqual(a.links.attrs.role, 'group');
	assert.strictEqual(a.badgeSpecs.length, plan.rooms.length, 'badge specs for incremental updates');
	assert(a.heat.attrs['aria-label'] && a.badges.attrs['aria-label'] && a.links.attrs['aria-label'], 'localized aria labels');
});

test('importState enforces router-side 650 KB custom image ceiling', () => {
	const huge = {
		format: 'zmesh-floorplan', version: 1, planId: 'custom',
		custom: {
			dataUrl: 'data:image/png;base64,' + 'A'.repeat(649990),
			name: 'big', aspect: 0.72
		},
		positions: {}, edits: {}, coverage: false
	};
	assert.throws(() => floorplan.importState(huge), /smaller image|更小的图片/);
});

console.log('\nAdversarial suite:', passed, 'passed,', failed, 'failed');
process.exit(failed ? 1 : 0);
