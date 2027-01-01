'use strict';
/*
 * Unit tests + quantitative before/after evaluation for the 802.11s SNR
 * rendering algorithm on the simulated 180-client / 8-link Mesh scenario.
 */
const fs = require('fs');
const path = require('path');
const { loadModule } = require('./load_luci');

const SRC = path.join(__dirname, '..', 'htdocs', 'luci-static', 'resources', 'zmesh');
const signal_ie = loadModule(path.join(SRC, 'signal_ie.js'));
const floorplan = loadModule(path.join(SRC, 'floorplan.js'));
function svgElStub(tag) {
	const el = {
		tagName: tag, attrs: {}, childNodes: [], textContent: '',
		setAttribute(k, v) { this.attrs[k] = String(v); },
		getAttribute(k) { return this.attrs[k] || null; },
		appendChild(c) { this.childNodes.push(c); return c; },
		querySelectorAll(sel) {
			const cls = sel.replace(/^\./, '');
			const out = [];
			const walk = (n) => {
				(n.childNodes || []).forEach((c) => {
					if (String(c.attrs && c.attrs.class || '').split(/\s+/).includes(cls)) out.push(c);
					walk(c);
				});
			};
			walk(this);
			return out;
		}
	};
	return el;
}
const canvasStub = {
	createElement: () => ({
		width: 0, height: 0,
		getContext: () => ({
			createImageData: (w, h) => ({ data: new Uint8ClampedArray(w * h * 4) }),
			putImageData: () => {}
		}),
		toDataURL: () => 'data:image/png;base64,STUB'
	}),
	createElementNS: (ns, tag) => svgElStub(tag)
};
const coverage = loadModule(path.join(SRC, 'coverage.js'), {
	window: { localStorage: { getItem: () => '1', setItem: () => {}, removeItem: () => {} } },
	document: canvasStub,
	signal_ie, floorplan
});
const data = require('./fixture_gen').buildFixture();
const plan = floorplan.getTemplate(data.planId);

function assert(cond, msg) {
	if (!cond) throw new Error('ASSERT FAILED: ' + msg);
}
function mean(a) { return a.reduce((x, y) => x + y, 0) / a.length; }
function rmse(a) { return Math.sqrt(mean(a.map((x) => x * x))); }
function r1(v) { return Math.round(v * 100) / 100; }
function countNodes(el) {
	if (!el) return 0;
	return 1 + (el.childNodes || []).reduce((s, c) => s + countNodes(c), 0);
}

/* ---------- 1. IE parser unit tests ---------- */
const unit = [];
function test(name, fn) {
	fn();
	unit.push({ name, pass: true });
}
const sampleNode = data.nodes[0];
const sampleRep = signal_ie.parseIeBlob(sampleNode.ies);
const encodedByNode = (id) => data.clientTruth.filter((c) =>
	c.node === id && ['valid', 'high_noise', 'snr_out_of_range', 'inconsistent'].includes(c.category)).length;
test('valid Associated Stations IE TLV parses every encoded record and rejects bad SNR', () => {
	assert(sampleRep.ok, 'blob ok');
	assert(sampleRep.assoc.length + sampleRep.rejected.length === encodedByNode('R0'),
		'all encoded records accounted');
	assert(sampleRep.rejected.length === 4, '4 invalid SNR records rejected');
	assert(sampleRep.ieCount >= 3, 'skipped decoy IEs');
});
test('truncated TLV is rejected without crashing earlier IEs', () => {
	const rep = signal_ie.parseIeBlob(data.nodes[1].ies);
	assert(!rep.ok && rep.reason === 'tlv_value_truncated', 'truncation detected');
	assert(rep.assoc.length > 0, 'valid records retained before truncation');
});
test('foreign-OUI vendor IE is ignored while valid IE survives', () => {
	const rep = signal_ie.parseIeBlob(data.nodes[3].ies);
	assert(!rep.rejected.some((r) => r.reason === 'oui_mismatch'), 'foreign OUI not counted as ZMesh rejection');
	assert(rep.assoc.length > 0, 'valid records kept');
});
test('record-count mismatch is rejected', () => {
	const rep = signal_ie.parseIeBlob(data.nodes[5].ies);
	assert(rep.rejected.some((r) => r.reason === 'record_length_mismatch'), 'count mismatch flagged');
	assert(rep.assoc.length > 0, 'valid records kept');
});
test('out-of-range SNR is rejected', () => {
	const bad = signal_ie.validateSnrRecord({ snr: 255, rssi: -55, noise: -92 });
	assert(!bad.ok && bad.reason === 'snr_out_of_range', '255 rejected');
});
test('inconsistent SNR vs RSSI-Noise is rejected', () => {
	const bad = signal_ie.validateSnrRecord({ snr: 60, rssi: -55, noise: -92 });
	assert(!bad.ok && bad.reason === 'snr_rssi_noise_inconsistent', 'inconsistency rejected');
});
test('malformed hex does not throw', () => {
	const rep = signal_ie.parseIeBlob('dd0zffff');
	assert(!rep.ok && rep.reason === 'malformed_hex', 'hex rejected');
});
test('Signal Strength IE parses valid mesh peer link SNR', () => {
	const l = data.nodes[0].mesh_links[0];
	const rep = signal_ie.parseIeBlob(l.ies);
	assert(rep.ok && rep.mesh.length === 1, 'mesh IE parsed');
	assert(rep.mesh[0].snr === Math.round(l.link_rssi_dbm - l.noise_dbm), 'mesh SNR value');
});
test('invalid IE never poisons valid samples in collectTelemetry', () => {
	const tel = signal_ie.collectTelemetry(data.nodes, data.placements, plan);
	assert(tel.sources.length === 6, '6 sources');
	assert(tel.stats.rejectedRecords > 0, 'rejections recorded');
	assert(tel.stats.malformedBlobs >= 1, 'malformed blobs counted');
});

/* rpcd supplies readings, not x/y. Only explicitly placed clients have a
 * floor plan coordinate. A station identity is scoped to its serving AP. */
const root = '02:00:00:00:00:01', leaf = '02:00:00:00:00:02';
const sta = '02:00:00:00:AA:BB';
const ctl = { node_id: root, __topoNodeKey: 'n:' + root, role: 'controller', txpower: 20 };
const ap = { node_id: leaf, __topoNodeKey: 'n:' + leaf, role: 'agent', txpower: 18,
	parent_node_id: root, backhaul_type: '80211s', hops: 1 };
const pts = { [ctl.__topoNodeKey]: { x: 100, y: 100 }, [ap.__topoNodeKey]: { x: 650, y: 200 } };
test('client SNR follows its placed Wi-Fi station, including colon-separated MACs', () => {
	const c = { mac: sta, signal: -60, noise_dbm: -94, assoc_snr: 34, conn_type: 'wifi' };
	const p = { ...pts, ['c:' + ap.__topoNodeKey + ':' + sta.toLowerCase()]: { x: 180, y: 300 } };
	const sample = (n, map, client) => signal_ie.collectTelemetry([{ ...n, clients: [client] }], map, plan);
	assert(sample(ap, p, c).stats.assocSamples === 1, 'fixed client');
	assert(sample(ctl, p, c).stats.assocSamples === 0, 'other AP');
	assert(sample(ap, pts, c).stats.assocSamples === 0, 'no known location');
	for (const conn_type of ['wired', 'lan'])
		assert(!sample(ap, p, { ...c, conn_type }).stats.assocSamples, 'wired client');
	assert(!sample({ ...ap, need_admit: true }, p, c).sources.length, 'admission pending');
});
test('one-hop station dump on the child describes a link to its parent', () => {
	const l = { peer_mac: '02:00:00:00:00:03', link_rssi_dbm: -70, noise_dbm: -94, mesh_snr: 24 };
	const child = { ...ap, mesh_links: [l] };
	const rep = coverage.prepare(plan, [child, ctl], pts);
	const line = rep.links.childNodes.find(n => n.tagName === 'line');
	assert(line && line.attrs.x1 === '650' && line.attrs.x2 === '100', 'draw child to parent');
	assert(rep.linkRecords[0].loss > 0 && rep.linkRecords[0].snr === 24, 'measured signal and distance');
	for (const n of [{ ...child, hops: 2 }, { ...child, backhaul_type: 'wired' }, { ...child, parent_node_id: '' }])
		assert(!signal_ie.collectTelemetry([n, ctl], pts, plan).stats.meshSamples, 'no inferred link');
	assert(!signal_ie.collectTelemetry([child, ctl], { [ap.__topoNodeKey]: pts[ap.__topoNodeKey] }, plan).stats.meshSamples,
		'no calibration from missing endpoint');
	const reverse = { ...ctl, mesh_links: [{ ...l, peer_node_id: leaf }] };
	const r = signal_ie.collectTelemetry([reverse, ap], pts, plan);
	assert(r.links[0].toKey === ap.__topoNodeKey && r.links[0].loss === rep.linkRecords[0].loss, 'explicit target');
	assert(!signal_ie.collectTelemetry([reverse, { ...ap, need_admit: true }], pts, plan).stats.meshSamples,
		'do not calibrate through a pending peer');
});

/* ---------- 2. Before / after rendering state ---------- */
function stripIes(nodes) {
	return JSON.parse(JSON.stringify(nodes)).map((n) => {
		delete n.ies;
		delete n.noise_floor_dbm;
		(n.clients || []).forEach((c) => { delete c.ies; delete c.assoc_ie_snr; });
		(n.mesh_links || []).forEach((l) => { delete l.ies; });
		return n;
	});
}
function srcRooms(plan, sources) {
	return sources.map((s) => coverage.signalAt ? roomFor(plan, s.x, s.y) : null);
}
function roomFor(plan, x, y) {
	return plan.rooms.find((r) => x >= r.x && x <= r.x + r.w && y >= r.y && y <= r.y + r.h) || null;
}
function predict(plan, sources, pt) {
	const ppm = signal_ie.planPpm(plan);
	let best = -120;
	for (const s of sources) {
		const rs = roomFor(plan, s.x, s.y);
		const rp = roomFor(plan, pt.x, pt.y);
		const args = [plan, sources, pt.x, pt.y, ppm,
			sources.map((q) => (roomFor(plan, q.x, q.y) || {}).id || ''),
			sources.map((q) => !!roomFor(plan, q.x, q.y))];
		/* Prefer exported signalAt if available; otherwise identical formula. */
		const val = coverage.signalAt ? coverage.signalAt.apply(null, args) : (() => {
			const dM = Math.sqrt(((pt.x - s.x) / ppm) ** 2 + ((pt.y - s.y) / ppm) ** 2);
			let loss = 56 + 10 * 2.8 * Math.log10(Math.max(1, dM));
			if (rs && rp && rs.id !== rp.id) loss += 8;
			loss += Math.floor(dM / 2.5) * 3;
			return s.power - loss;
		})();
		if (val > best) best = val;
	}
	return best;
}
function grade(rssi) {
	return rssi >= -50 ? 'excellent' : rssi >= -65 ? 'good' : 'poor';
}

const beforeNodes = stripIes(data.nodes);
const t0 = Date.now();
const before = coverage.prepare(plan, beforeNodes, data.placements);
const tBefore = Date.now() - t0;
const t1 = Date.now();
const after = coverage.prepare(plan, data.nodes, data.placements);
const tAfter = Date.now() - t1;
assert(before && after, 'both prepared');

/* Cache-hit check on identical state (heat PNG cache + SVG sig early return). */
const sameSig = after.sig;
const t2 = Date.now();
const changed = coverage.refreshSvg({
	classList: { contains: () => true, add: () => {}, remove: () => {} },
	querySelectorAll: () => [], querySelector: () => null,
	_zmeshCoverage: { sig: sameSig }
}, plan, data.nodes, data.placements);
assert(changed === false, 'identical state produces no SVG rebuild');
const tCached = Date.now() - t2;

function evaluate(sources, truth) {
	const errs = truth.map((t) => predict(plan, sources, t) - t.trueRssi);
	const abs = errs.map(Math.abs);
	const grades = truth.map((t) => grade(predict(plan, sources, t)) === t.grade ? 1 : 0);
	return {
		maeDb: r1(mean(abs)), rmseDb: r1(rmse(errs)),
		maxAbsDb: r1(Math.max(...abs)), biasDb: r1(mean(errs)),
		gradeAccuracyPct: r1(100 * mean(grades))
	};
}

const roomBefore = evaluate(before.sources, data.roomTruth);
const roomAfter = evaluate(after.sources, data.roomTruth);
const cliBefore = evaluate(before.sources, data.clientTruth);
const cliAfter = evaluate(after.sources, data.clientTruth);

/* Per-client-category improvement (IE-valid vs fallback). */
const byCat = {};
data.clientTruth.forEach((c) => {
	const eb = Math.abs(predict(plan, before.sources, c) - c.trueRssi);
	const ea = Math.abs(predict(plan, after.sources, c) - c.trueRssi);
	if (!byCat[c.category]) byCat[c.category] = { n: 0, before: 0, after: 0 };
	byCat[c.category].n++;
	byCat[c.category].before += eb;
	byCat[c.category].after += ea;
});
Object.keys(byCat).forEach((k) => {
	byCat[k].before = r1(byCat[k].before / byCat[k].n);
	byCat[k].after = r1(byCat[k].after / byCat[k].n);
});

/* Mesh link SNR accuracy: before = power-budget SNR, after = IE SNR / power fallback. */
function fallbackLinkSnr(truth) {
	const spec = data.nodeSpec.find((n) => n.id === truth.from);
	return spec.txpower - signal_ie.pathLoss(truth.distanceM, truth.wall) - signal_ie.NOISE_DEFAULT;
}
function telLink(id) { return after.linkRecords.find((x) => x.linkId === id); }
assert(data.linkTruth.every((l) => !!telLink(l.link_id)), 'all links resolved by link_id');
const linkBeforeErr = data.linkTruth.map((l) => Math.abs(fallbackLinkSnr(l) - l.trueSnr));
const linkAfterErr = data.linkTruth.map((l) => {
	const tel = telLink(l.link_id);
	const snr = tel.snr !== null ? tel.snr : fallbackLinkSnr(l);
	return Math.abs(snr - l.trueSnr);
});
const linkValid = data.linkTruth.filter((l) => l.category === 'valid')
	.map((l) => ({ truth: l, tel: telLink(l.link_id) }));
const linkValidAfterErr = linkValid.map((x) => Math.abs(x.tel.snr - x.truth.trueSnr));

/* Source classification breakdown. */
const sourcesAfter = after.sources.map((s) => ({
	key: s.key, power: s.power, fallbackPower: s.fallbackPower,
	source: s.source, snrSamples: s.snrSamples,
	meshPower: s.meshPower, meshSource: s.meshSource
}));

/* Pure-fallback regression: if every IE is absent/corrupt, the algorithm must
 * reproduce PR #669 power-only sources exactly (no silent drift). */
const allCorrupt = stripIes(data.nodes);
allCorrupt.forEach((n) => { n.ies = 'dd04aabbcc41'; });
const fallback = coverage.prepare(plan, allCorrupt, data.placements);
assert(fallback && fallback.sources.length === before.sources.length, 'fallback sources count');
const maxFallbackDelta = Math.max(...fallback.sources.map((s, i) =>
	Math.abs(s.power - before.sources[i].power)));
assert(maxFallbackDelta === 0, 'pure fallback matches power-only exactly');
assert(fallback.stats.powerFallbackNodes === data.nodes.length, 'all nodes fell back');

const metrics = {
	pureFallbackRegression: {
		maxPowerDeltaDb: maxFallbackDelta,
		fallbackNodes: fallback.stats.powerFallbackNodes,
		sourcesIdentical: true
	},
	scenario: {
		plan: data.planId, ppm: data.ppm, nodes: data.nodes.length,
		clients: data.clientTruth.length, meshLinks: data.linkTruth.length,
		roomSamples: data.roomTruth.length, categories: data.categories
	},
	unitTests: unit,
	stats: after.stats,
	sourcesBefore: before.sources.map((s) => ({ key: s.key, power: s.power, source: s.source })),
	sourcesAfter,
	roomSamples: { before: roomBefore, after: roomAfter },
	clients: { before: cliBefore, after: cliAfter },
	clientsByCategory: byCat,
	meshLinks: {
		beforeMaeSnrDb: r1(mean(linkBeforeErr)),
		afterMaeSnrDb: r1(mean(linkAfterErr)),
		validIeMaeSnrDb: r1(mean(linkValidAfterErr)),
		validIeCount: linkValid.length,
		fallbackCount: after.linkRecords.filter((l) => l.source === signal_ie.SOURCE_POWER).length,
		detail: after.linkRecords.map((l) => ({
			linkId: l.linkId, key: l.key, source: l.source, snr: l.snr,
			trueSnr: (data.linkTruth.find((t) => t.link_id === l.linkId) || {}).trueSnr
		}))
	},
	performance: {
		prepareBeforeMs: tBefore, prepareAfterMs: tAfter,
		cacheHitMs: tCached,
		svgNodesBefore: countNodes(before.heat) + countNodes(before.badges),
		svgNodesAfter: countNodes(after.heat) + countNodes(after.badges) + countNodes(after.links)
	},
	signatures: { before: before.sig.slice(0, 160), after: after.sig.slice(0, 160) }
};
if (process.env.ZM_TEL_WRITE_METRICS) {
	fs.mkdirSync(process.env.ZM_TEL_WRITE_METRICS, { recursive: true });
	fs.writeFileSync(path.join(process.env.ZM_TEL_WRITE_METRICS, 'metrics.json'), JSON.stringify(metrics, null, 2));
}
console.log(JSON.stringify({
	unit: unit.length + ' passed',
	stats: metrics.stats,
	room: metrics.roomSamples,
	clients: metrics.clients,
	byCat: metrics.clientsByCategory,
	links: metrics.meshLinks,
	perf: metrics.performance
}, null, 2));
