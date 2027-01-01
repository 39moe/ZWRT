'use strict';
/*
 * Material-based indoor propagation, doorway aperture geometry, blind-zone
 * metric, cross-floor slab compatibility and heat-raster performance tests.
 * CommonJS, Node 18/21, zero external dependencies.
 */
const assert = require('assert');
const path = require('path');
const { performance } = require('perf_hooks');
const { loadModule } = require('./load_luci');
const { buildFixture } = require('./fixture_gen');

const SRC = path.join(__dirname, '..', 'htdocs', 'luci-static', 'resources', 'zmesh');
const signal_ie = loadModule(path.join(SRC, 'signal_ie.js'));
const floorplan = loadModule(path.join(SRC, 'floorplan.js'));

function svgElStub(tag) {
	const el = {
		tagName: tag, attrs: {}, childNodes: [], textContent: '',
		setAttribute(k, v) { this.attrs[k] = String(v); },
		getAttribute(k) { return Object.prototype.hasOwnProperty.call(this.attrs, k) ? this.attrs[k] : null; },
		removeAttribute(k) { delete this.attrs[k]; },
		appendChild(c) { this.childNodes.push(c); c.parentNode = el; return c; },
		insertBefore(c, ref) {
			const i = this.childNodes.indexOf(ref);
			if (i < 0) this.childNodes.push(c); else this.childNodes.splice(i, 0, c);
			c.parentNode = el;
			return c;
		},
		removeChild(c) {
			const i = this.childNodes.indexOf(c);
			if (i >= 0) this.childNodes.splice(i, 1);
			c.parentNode = null;
			return c;
		},
		querySelector() { return null; },
		querySelectorAll() { return []; }
	};
	return el;
}

function makeDoc() {
	return {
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
}

const covWindow = { localStorage: { getItem: () => '1', setItem: () => {}, removeItem: () => {} } };
const coverage = loadModule(path.join(SRC, 'coverage.js'), {
	window: covWindow, document: makeDoc(), signal_ie, floorplan, _: (s) => s
});

let passed = 0, failed = 0;
const failures = [];
function test(name, fn) {
	try {
		fn();
		passed++;
		console.log('PASS', name);
	} catch (e) {
		failed++;
		failures.push(name + ': ' + (e && e.message ? e.message : String(e)));
		console.error('FAIL', name, '-', e && e.stack ? e.stack : e);
	}
}

function median(arr) {
	const a = arr.slice().sort((x, y) => x - y);
	const m = Math.floor(a.length / 2);
	return a.length % 2 ? a[m] : (a[m - 1] + a[m]) / 2;
}

function walk(el, fn) {
	fn(el);
	(el.childNodes || []).forEach((c) => walk(c, fn));
}

const MATS = [ 'glass', 'wood', 'brick', 'lowe', 'concrete', 'metal' ];

/* 1. Material table values, band ordering and physical monotonicity. */
test('WALL_MATERIALS exposes six materials with 5G >= 2.4G and sensible ordering', () => {
	MATS.forEach((m) => {
		const entry = signal_ie.WALL_MATERIALS[m];
		assert(entry && typeof entry === 'object', 'material entry exists: ' + m);
		const l24 = entry['2.4G'], l5 = entry['5G'];
		assert(Number.isFinite(l24) && Number.isFinite(l5) && l24 > 0 && l5 > 0, 'positive losses for ' + m);
		assert(l5 >= l24, '5G attenuation >= 2.4G for ' + m);
		assert.strictEqual(signal_ie.materialAttenuationDb(m, '2.4G'), l24);
		assert.strictEqual(signal_ie.materialAttenuationDb(m, '5G'), l5);
	});
	for (const band of [ '2.4G', '5G' ]) {
		for (let i = 1; i < MATS.length; i++) {
			assert(signal_ie.WALL_MATERIALS[MATS[i - 1]][band] < signal_ie.WALL_MATERIALS[MATS[i]][band],
				MATS[i - 1] + ' < ' + MATS[i] + ' at ' + band);
		}
	}
	assert.strictEqual(signal_ie.materialPathLoss(2, '2.4G', 10) < signal_ie.materialPathLoss(2, '5G', 10) + 10, true);
});

/* 2. CommonJS module surface is intact (no shadowed duplicate exports). */
test('CommonJS require exposes propagation model helpers alongside telemetry', () => {
	const cjs = require(path.join(SRC, 'signal_ie.js'));
	assert.strictEqual(typeof cjs.propagationLoss, 'function');
	assert.strictEqual(typeof cjs.createFieldEvaluator, 'function');
	assert.strictEqual(typeof cjs.rayWallLoss, 'function');
	assert.strictEqual(typeof cjs.buildWallModel, 'function');
	assert.strictEqual(typeof cjs.parseIeBlob, 'function');
	assert.strictEqual(typeof coverage.blindZoneRatio, 'function');
});

/* 3. Ray loss differentiates materials and door opening beats solid wall. */
test('rayWallLoss gives distinct glass/brick/concrete losses and lower door loss', () => {
	const results = {};
	for (const wm of [ 'glass', 'brick', 'concrete' ]) {
		const plan = {
			id: 'mat-' + wm, width: 500, height: 400, area: 30,
			rooms: [
				{ id: 'a', x: 0, y: 0, w: 200, h: 300, kind: 'bed', wallMaterial: wm },
				{ id: 'b', x: 200, y: 0, w: 200, h: 300, kind: 'bed', wallMaterial: wm }
			]
		};
		const wmModel = signal_ie.buildWallModel(plan);
		/* Locate the interior vertical segment on x = 200. */
		let seg = -1;
		for (let i = 0; i < wmModel.n; i++) {
			if (wmModel.dx[i] === 0 && wmModel.x0[i] === 200 && Math.abs(wmModel.dy[i]) >= 300) {
				seg = i; break;
			}
		}
		assert(seg >= 0, 'shared vertical segment found for ' + wm);
		assert.strictEqual(wmModel.hasDoor[seg], 1, 'shared span >= 70 has door');
		assert.strictEqual(wmModel.doorMat[seg], 'wood', 'interior door leaf is wood');
		const len = Math.abs(wmModel.dy[seg]);
		const doorU = (wmModel.dU0[seg] + wmModel.dU1[seg]) / 2;
		const doorWidthPx = (wmModel.dU1[seg] - wmModel.dU0[seg]) * len;
		assert(doorWidthPx >= 34 - 1e-6 && doorWidthPx <= 56 + 1e-6, 'door width in 34..56 px: ' + doorWidthPx);
		const yDoor = wmModel.y0[seg] + doorU * wmModel.dy[seg];
		const ySolid = wmModel.y0[seg] + 0.06 * wmModel.dy[seg];
		const solid5 = signal_ie.rayWallLoss(wmModel, 100, ySolid, 300, ySolid, '5G');
		const door5 = signal_ie.rayWallLoss(wmModel, 100, yDoor, 300, yDoor, '5G');
		const solid24 = signal_ie.rayWallLoss(wmModel, 100, ySolid, 300, ySolid, '2.4G');
		const door24 = signal_ie.rayWallLoss(wmModel, 100, yDoor, 300, yDoor, '2.4G');
		assert(solid5 > door5 + 1, wm + ' 5G door loss ' + door5 + ' < solid ' + solid5);
		assert(solid24 > door24, wm + ' 2.4G door loss < solid');
		assert(solid24 < solid5, wm + ' 2.4G wall loss below 5G');
		results[wm] = { solid5, door5, solid24 };
	}
	assert(results.glass.solid5 < results.brick.solid5 && results.brick.solid5 < results.concrete.solid5,
		'glass < brick < concrete solid wall loss');
	assert(results.glass.solid24 < results.brick.solid24 && results.brick.solid24 < results.concrete.solid24,
		'glass < brick < concrete 2.4G loss');

	/* Exterior entry doors use metal leaf type and stay below outer wall loss. */
	const outerSeg = (() => {
		const wmModel = signal_ie.buildWallModel({
			id: 'outer-check', width: 300, height: 300, area: 10,
			rooms: [ { id: 'r', x: 40, y: 40, w: 200, h: 200, kind: 'living' } ]
		});
		for (let i = 0; i < wmModel.n; i++) {
			if (wmModel.hasDoor[i] && wmModel.doorMat[i] === 'metal')
				return { m: wmModel, i };
		}
		return null;
	})();
	assert(outerSeg, 'exterior entry metal door exists');
	assert(outerSeg.m.d5[outerSeg.i] < outerSeg.m.m5[outerSeg.i] &&
		outerSeg.m.d24[outerSeg.i] < outerSeg.m.m24[outerSeg.i], 'metal entry door below solid concrete wall');
});

/* 4. Door u coordinate follows true overlap interval and segment direction. */
test('door position maps overlap centre along positive and negative segment directions', () => {
	const plan = {
		id: 'offset-rooms', width: 800, height: 600, area: 60,
		rooms: [
			{ id: 'a', x: 0, y: 0, w: 220, h: 400, kind: 'bed' },
			{ id: 'b', x: 220, y: 60, w: 240, h: 240, kind: 'living' },
			{ id: 'c', x: 0, y: 400, w: 220, h: 120, kind: 'bed' }
		]
	};
	const wm = signal_ie.buildWallModel(plan);
	let checkedNeg = 0, checkedAny = 0;
	for (let i = 0; i < wm.n; i++) {
		if (!wm.hasDoor[i])
			continue;
		const horiz = wm.dy[i] === 0;
		const uMid = (wm.dU0[i] + wm.dU1[i]) / 2;
		const doorCenterCoord = horiz ? (wm.x0[i] + uMid * wm.dx[i]) : (wm.y0[i] + uMid * wm.dy[i]);
		const segLo = horiz ? Math.min(wm.x0[i], wm.x0[i] + wm.dx[i]) : Math.min(wm.y0[i], wm.y0[i] + wm.dy[i]);
		const segHi = horiz ? Math.max(wm.x0[i], wm.x0[i] + wm.dx[i]) : Math.max(wm.y0[i], wm.y0[i] + wm.dy[i]);
		/* Widest real overlap interval between [segLo,segHi] and an adjoining room span. */
		let bestW = 0, oCenter = NaN;
		plan.rooms.forEach((r) => {
			const lo = horiz ? r.x : r.y, hi = horiz ? (r.x + r.w) : (r.y + r.h);
			const oLo = Math.max(segLo, lo), oHi = Math.min(segHi, hi);
			if (oHi - oLo > bestW) { bestW = oHi - oLo; oCenter = (oLo + oHi) / 2; }
		});
		if (bestW >= 70) {
			/* Physical door midpoint must coincide with true overlap centre. */
			assert(Math.abs(doorCenterCoord - oCenter) < 1e-6,
				'door centre ' + doorCenterCoord + ' equals overlap centre ' + oCenter);
			assert(doorCenterCoord > segLo && doorCenterCoord < segHi, 'door centre inside segment');
			assert(uMid > 0 && uMid < 1, 'u midpoint strictly within (0,1)');
			/* Ray perpendicular to the wall passing through the door midpoint. */
			const dA = horiz ? [ doorCenterCoord, wm.y0[i] - 60 ] : [ wm.x0[i] - 60, doorCenterCoord ];
			const dB = horiz ? [ doorCenterCoord, wm.y0[i] + 60 ] : [ wm.x0[i] + 60, doorCenterCoord ];
			const dLoss = signal_ie.rayWallLoss(wm, dA[0], dA[1], dB[0], dB[1], '5G');
			const uOff = wm.dU1[i] < 0.85 ? wm.dU1[i] + (1 - wm.dU1[i]) * 0.5 : wm.dU0[i] * 0.5;
			const offCoord = horiz ? (wm.x0[i] + uOff * wm.dx[i]) : (wm.y0[i] + uOff * wm.dy[i]);
			const sA = horiz ? [ offCoord, wm.y0[i] - 60 ] : [ wm.x0[i] - 60, offCoord ];
			const sB = horiz ? [ offCoord, wm.y0[i] + 60 ] : [ wm.x0[i] + 60, offCoord ];
			const sLoss = signal_ie.rayWallLoss(wm, sA[0], sA[1], sB[0], sB[1], '5G');
			assert(dLoss < sLoss, 'door ray loss ' + dLoss + ' < off-door ray loss ' + sLoss);
			checkedAny++;
			if (wm.dx[i] < 0 || wm.dy[i] < 0) checkedNeg++;
		}
	}
	assert(checkedAny >= 2, 'checked multiple interior doorways: ' + checkedAny);
	assert(checkedNeg >= 1, 'exercised negative dx/dy wall direction mapping');
});

test('interior segment with shared span < 70px gets hasDoor = 0', () => {
	const plan = {
		id: 'narrow-span', width: 500, height: 500, area: 40,
		rooms: [
			{ id: 'a', x: 0, y: 0, w: 200, h: 200, kind: 'bed' },
			{ id: 'b', x: 150, y: 200, w: 200, h: 200, kind: 'bed' }
		]
	};
	const wm = signal_ie.buildWallModel(plan);
	let narrowSeg = -1;
	for (let i = 0; i < wm.n; i++) {
		if (wm.dy[i] === 0 && wm.y0[i] === 200) {
			const lo = Math.min(wm.x0[i], wm.x0[i] + wm.dx[i]), hi = Math.max(wm.x0[i], wm.x0[i] + wm.dx[i]);
			if (hi - lo === 50) narrowSeg = i;
		}
	}
	assert(narrowSeg >= 0, '50px shared overlap segment exists');
	assert.strictEqual(wm.hasDoor[narrowSeg], 0, 'no artificial doorway on 50px overlap');
});

test('oblique incidence adds angle loss compared with normal incidence', () => {
	const plan = {
		id: 'angle-test', width: 600, height: 600, area: 50,
		rooms: [
			{ id: 'a', x: 50, y: 50, w: 200, h: 300, kind: 'bed', wallMaterial: 'brick' },
			{ id: 'b', x: 250, y: 50, w: 200, h: 300, kind: 'bed', wallMaterial: 'brick' }
		]
	};
	const wm = signal_ie.buildWallModel(plan);
	const normalLoss = signal_ie.rayWallLoss(wm, 120, 80, 380, 80, '5G');
	const obliqueLoss = signal_ie.rayWallLoss(wm, 120, 30, 380, 130, '5G');
	assert(obliqueLoss > normalLoss, 'oblique ' + obliqueLoss + ' > normal ' + normalLoss);
});

/* 5. blindZoneRatio contract. */
test('blindZoneRatio stays in [0,1] and strong sources leave fewer blind spots than weak ones', () => {
	const plan = floorplan.getTemplate('fourbed');
	const mk = (power) => [ { x: 490, y: 170, power, bands: '5G' } ];
	const bStrong = coverage.blindZoneRatio(plan, mk(25));
	const bWeak = coverage.blindZoneRatio(plan, mk(1));
	const bDefault = coverage.blindZoneRatio(plan, mk(2));
	const bExplicit = coverage.blindZoneRatio(plan, mk(2), -95);
	for (const v of [ bStrong, bWeak, bDefault, bExplicit ]) {
		assert(Number.isFinite(v) && v >= 0 && v <= 1, 'ratio in [0,1]: ' + v);
	}
	assert(bStrong < bWeak, 'strong blind ratio ' + bStrong + ' < weak ' + bWeak);
	assert.strictEqual(bDefault, bExplicit, 'default threshold is -95 dBm');
	const strictHigh = coverage.blindZoneRatio(plan, mk(20), -40);
	assert(Number.isFinite(strictHigh) && strictHigh >= 0 && strictHigh <= 1);
});

/* 6. Cross-floor slab attenuation compatibility. */
test('crossFloorLossDb matches slab table and integrates with sources and field evaluator', () => {
	assert.strictEqual(signal_ie.crossFloorLossDb(0, 'concrete'), 0);
	assert.strictEqual(signal_ie.crossFloorLossDb(1, 'concrete'), 18);
	assert.strictEqual(signal_ie.crossFloorLossDb(1, 'wood'), 7);
	assert.strictEqual(signal_ie.crossFloorLossDb(1, 'open'), 1.5);
	assert.strictEqual(signal_ie.crossFloorLossDb(3, 'wood'), 3 * signal_ie.crossFloorLossDb(1, 'wood'));
	assert.strictEqual(signal_ie.crossFloorLossDb(-2, 'wood'), signal_ie.crossFloorLossDb(2, 'wood'));
	assert.strictEqual(signal_ie.crossFloorLossDb(NaN, 'concrete'), 0);
	assert.strictEqual(signal_ie.crossFloorLossDb(Infinity, 'concrete'), 0);
	assert(signal_ie.slabAttenuationDb('wood') < signal_ie.slabAttenuationDb('concrete'));

	const data = buildFixture();
	const plan = floorplan.getTemplate(data.planId);
	const nodes = data.nodes.map((n, idx) => idx === 0 ?
		Object.assign({}, n, { floor_delta: 1, slab_material: 'wood' }) : n);
	const tel = signal_ie.collectTelemetry(nodes, data.placements, plan);
	const cfSrc = tel.sources.find((s) => s.source === signal_ie.SOURCE_CROSS_FLOOR);
	assert(cfSrc, 'cross-floor source emitted');
	const expectedPower = Math.max(0, Math.round((cfSrc.fallbackPower - signal_ie.crossFloorLossDb(1, 'wood')) * 10) / 10);
	assert.strictEqual(cfSrc.power, expectedPower);
	const ev = signal_ie.createFieldEvaluator(plan, tel.sources);
	const rssi = ev.bestRssiAt(plan.width * 0.5, plan.height * 0.5);
	assert(Number.isFinite(rssi));
	const ratio = coverage.blindZoneRatio(plan, tel.sources);
	assert(ratio >= 0 && ratio <= 1);
});

/* 7. Evaluator vs per-link propagationLoss consistency. */
test('createFieldEvaluator matches unified propagationLoss at sampled room points', () => {
	const data = buildFixture();
	const plan = floorplan.getTemplate(data.planId);
	const tel = signal_ie.collectTelemetry(data.nodes, data.placements, plan);
	const ev = signal_ie.createFieldEvaluator(plan, tel.sources);
	let maxErr = 0;
	data.roomTruth.forEach((pt) => {
		let ref = -120;
		tel.sources.forEach((s) => {
			const band = (s.bands && s.bands.indexOf('5G') < 0 && s.bands.indexOf('2.4G') >= 0) ? '2.4G' : '5G';
			const v = s.power - signal_ie.propagationLoss(plan, s.x, s.y, pt.x, pt.y, band);
			if (v > ref) ref = v;
		});
		maxErr = Math.max(maxErr, Math.abs(ev.bestRssiAt(pt.x, pt.y) - ref));
	});
	assert(maxErr < 0.05, 'max evaluator divergence ' + maxErr + ' dB');
});

/* 8. prepare() timing on fixture (non-cached placements changes) and PNG cache. */
const perfStats = {};
test('coverage.prepare non-cached heat computation and 160px field evaluation are fast', () => {
	const data = buildFixture();
	const plan = floorplan.getTemplate(data.planId);
	/* Cold prepare on initial placements. */
	const tCold0 = performance.now();
	const coldRep = coverage.prepare(plan, data.nodes, data.placements);
	const coldMs = performance.now() - tCold0;
	assert(coldRep && coldRep.heat, 'cold prepare produced heat map');

	const prepTimes = [];
	for (let k = 0; k < 30; k++) {
		const placements = Object.assign({}, data.placements, {
			'n:mesh-r0': { x: 490 + (k + 1) * 3.17, y: 170 + ((k % 7) - 3) * 2.3 }
		});
		const t0 = performance.now();
		const rep = coverage.prepare(plan, data.nodes, placements);
		prepTimes.push(performance.now() - t0);
		assert(rep && rep.heat, 'prepared run ' + k);
	}
	const prepMedian = median(prepTimes);

	const sources = signal_ie.collectTelemetry(data.nodes, data.placements, plan).sources;
	const W = plan.width, H = plan.height;
	const ch = Math.max(24, Math.min(200, Math.round(160 * H / W)));
	const fieldTimes = [];
	for (let r = 0; r < 25; r++) {
		const t0 = performance.now();
		const ev = signal_ie.createFieldEvaluator(plan, sources);
		for (let py = 0; py < ch; py++)
			for (let px = 0; px < 160; px++)
				ev.bestRssiAt((px + 0.5) * W / 160, (py + 0.5) * H / ch);
		fieldTimes.push(performance.now() - t0);
	}
	const fieldMedian = median(fieldTimes);

	/* Identical state hits heatGet cache (unchanged heatGet/heatPut LRU). */
	const hrefOf = (rep) => rep.heat.childNodes[0].attrs.href;
	const pA = coverage.prepare(plan, data.nodes, data.placements);
	const tHit0 = performance.now();
	const pB = coverage.prepare(plan, data.nodes, data.placements);
	const hitMs = performance.now() - tHit0;
	assert.strictEqual(hrefOf(pA), hrefOf(pB), 'heat cache hit reuses identical PNG URL');

	perfStats.coldPrepareMs = Math.round(coldMs * 100) / 100;
	perfStats.nonCachedPrepareMedianMs = Math.round(prepMedian * 100) / 100;
	perfStats.nonCachedPrepareMinMs = Math.round(Math.min.apply(null, prepTimes) * 100) / 100;
	perfStats.fieldEval160MedianMs = Math.round(fieldMedian * 100) / 100;
	perfStats.cacheHitPrepareMs = Math.round(hitMs * 100) / 100;
	perfStats.roomMaeAfterDb = null;

	console.log('PERF', JSON.stringify(perfStats));
	assert(prepMedian < 60, 'median non-cached prepare < 60ms, got ' + prepMedian.toFixed(2));
	assert(fieldMedian <= 35, '160px grid 6-source field evaluation median <= 35ms, got ' + fieldMedian.toFixed(2));
});

/* 9. Legend keeps Strong/Weak labels and adds dBm ticks. */
test('buildLegend via prepare preserves Strong/Weak and adds dBm tick text', () => {
	const data = buildFixture();
	const plan = floorplan.getTemplate(data.planId);
	const rep = coverage.prepare(plan, data.nodes, data.placements);
	assert(rep && rep.badges);
	let legend = null;
	walk(rep.badges, (el) => {
		if (el.attrs && el.attrs['class'] === 'zmesh-fp-cov-legend') legend = el;
	});
	assert(legend, 'legend group present');
	const texts = [];
	walk(legend, (el) => { if (el.tagName === 'text') texts.push(el.textContent); });
	assert(texts.indexOf('Strong') >= 0, 'Strong label preserved');
	assert(texts.indexOf('Weak') >= 0, 'Weak label preserved');
	assert(texts.some((s) => s.indexOf('-42') >= 0 && s.indexOf('dBm') >= 0), '-42 dBm tick present');
	assert(texts.some((s) => s.indexOf('-80') >= 0 && s.indexOf('dBm') >= 0), '-80 dBm tick present');
});

const dataForMae = buildFixture();
const planForMae = floorplan.getTemplate(dataForMae.planId);
function roomPredictMae() {
	const rep = coverage.prepare(planForMae, dataForMae.nodes, dataForMae.placements);
	const ppm = signal_ie.planPpm(planForMae);
	let sum = 0;
	dataForMae.roomTruth.forEach((t) => {
		const best = coverage.signalAt(planForMae, rep.sources, t.x, t.y, ppm);
		sum += Math.abs(best - t.trueRssi);
	});
	return Math.round((sum / dataForMae.roomTruth.length) * 100) / 100;
}
const maeAfter = roomPredictMae();
console.log('MAE room-sample mean |predicted - truth| dB (signalAt):', maeAfter);
console.log('\nMaterial propagation suite: ' + passed + ' passed, ' + failed + ' failed');
if (failures.length)
	console.error(failures.join('\n'));
process.exit(failed ? 1 : 0);
