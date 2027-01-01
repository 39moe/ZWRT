// SPDX-License-Identifier: GPL-2.0-only
// Offline regression tests for the 3D orbit-style camera in floorplan.js.
// Run: node tests/floorplan_orbit_camera_test.js

'use strict';
const assert = require('assert');
const fs = require('fs');
const path = require('path');

const mem = Object.create(null);
const win = {
	localStorage: {
		getItem: k => (k in mem ? mem[k] : null),
		setItem: (k, v) => { mem[k] = String(v); },
		removeItem: k => { delete mem[k]; }
	}
};
const { loadModule } = require(path.join(__dirname, 'load_luci.js'));
const fp = loadModule(path.join(__dirname, '..', 'htdocs', 'luci-static', 'resources', 'zmesh', 'floorplan.js'), { window: win });

const plan = { width: 1000, height: 680, rooms: [] };
let passed = 0, failed = 0;
function test(name, fn) {
	try { fn(); passed++; console.log('PASS ' + name); }
	catch (e) { failed++; console.error('FAIL ' + name + ' -> ' + (e && e.message ? e.message : e)); }
}

function cornerBounds(m) {
	const pts = [ [ 0, 0 ], [ plan.width, 0 ], [ plan.width, plan.height ], [ 0, plan.height ] ]
		.map(([ x, y ]) => fp.projectPoint(m, x, y));
	const minU = Math.min(...pts.map(p => p.x)), maxU = Math.max(...pts.map(p => p.x));
	const minV = Math.min(...pts.map(p => p.y)), maxV = Math.max(...pts.map(p => p.y));
	return { minU, maxU, minV, maxV, pts };
}

test('default camera returns original fixed 30-degree isometric matrix', () => {
	assert.strictEqual(fp.getView3DCamera(), null);
	const m = fp.isoMatrix(plan);
	const c30 = 0.8660254, s30 = 0.5;
	const uSpan = (plan.width + plan.height) * c30, vSpan = (plan.width + plan.height) * s30;
	const wallH = 28;
	const scale = Math.min((plan.width * 0.94) / uSpan, (plan.height * 0.82) / vSpan);
	const f = Math.max(wallH + 14, (plan.height - vSpan * scale) * 0.5 + wallH * 0.35);
	assert.strictEqual(m.a, c30 * scale);
	assert.strictEqual(m.b, s30 * scale);
	assert.strictEqual(m.c, -c30 * scale);
	assert.strictEqual(m.d, s30 * scale);
	assert.strictEqual(m.e, plan.width / 2 - ((plan.width - plan.height) * c30 * 0.5) * scale);
	assert.strictEqual(m.f, f);
	assert.strictEqual(m.wallH, wallH);
});

test('custom yaw/pitch/zoom yields non-degenerate centered projection', () => {
	assert.strictEqual(fp.setView3DCamera({ yaw: 90, pitch: 45, zoom: 1.2 }), true);
	const cam = fp.getView3DCamera();
	assert.deepStrictEqual(cam, { yaw: 90, pitch: 45, zoom: 1.2, panX: 0, panY: 0 });
	const m = fp.isoMatrix(plan);
	assert.deepStrictEqual(m, fp.computeIsoMatrix(plan, cam));
	const det = m.a * m.d - m.b * m.c;
	assert(Math.abs(det) > 1e-6, 'projection matrix must be invertible');
	const b = cornerBounds(m);
	const centerU = (b.minU + b.maxU) / 2, centerV = (b.minV + b.maxV) / 2;
	assert(Math.abs(centerU - plan.width / 2) < 1e-6, 'projection should stay horizontally centered');
	assert(Math.abs(centerV - (plan.height / 2 + plan.height * 0.04)) < 1e-6, 'projection should stay vertically centered');
	assert(b.maxU - b.minU <= plan.width * 0.93 * cam.zoom, 'rotated plan must fit width at zoom');
	assert(b.maxV - b.minV <= plan.height * 0.73 * cam.zoom, 'tilted plan must fit height at zoom');
	assert(m.wallH < 28, 'more overhead pitch should shorten walls');
	assert(/^matrix\(-?[\d.]+,-?[\d.]+,-?[\d.]+,-?[\d.]+,-?[\d.]+,-?[\d.]+\)$/.test(fp.isoMatrixStr(m)));
});

test('yaw wraps 360 degrees and pitch/zoom/pan are clamped', () => {
	assert.strictEqual(fp.setView3DCamera({ yaw: -30, pitch: 0, zoom: 0.1, panX: -9999, panY: 9999 }), true);
	assert.deepStrictEqual(fp.getView3DCamera(), { yaw: 330, pitch: 5, zoom: 0.4, panX: -900, panY: 900 });
	assert.strictEqual(fp.setView3DCamera({ yaw: 400, pitch: 120, zoom: 9, panX: 120, panY: -80 }), true);
	assert.deepStrictEqual(fp.getView3DCamera(), { yaw: 40, pitch: 89, zoom: 3, panX: 120, panY: -80 });
	assert.strictEqual(fp.setView3DCamera({ yaw: NaN, pitch: 1, zoom: 1 }), false);
	assert.strictEqual(fp.getView3DCamera().yaw, 40, 'invalid camera update must not corrupt stored state');
});

test('CAD-style pan translates projection and zoom scales linearly', () => {
	fp.resetView3DCamera();
	assert.strictEqual(fp.setView3DCamera({ yaw: 60, pitch: 45, zoom: 1 }), true);
	const m1 = fp.isoMatrix(plan);
	assert.strictEqual(fp.setView3DCamera({ panX: 75, panY: -40 }), true);
	const m2 = fp.isoMatrix(plan);
	assert(Math.abs(m2.e - (m1.e + 75)) < 1e-6 && Math.abs(m2.f - (m1.f - 40)) < 1e-6,
		'pan must translate e/f by exact screen pixels');
	assert.strictEqual(fp.setView3DCamera({ zoom: 2 }), true);
	const m3 = fp.isoMatrix(plan);
	assert(Math.abs(m3.a - 2 * m1.a) < 1e-6 && Math.abs(m3.b - 2 * m1.b) < 1e-6,
		'zoom must scale the projection linearly');
	for (const pitch of [ 5, 89 ]) {
		fp.setView3DCamera({ yaw: 137, pitch: pitch, zoom: 1 });
		const m = fp.isoMatrix(plan);
		assert(Math.abs(m.a * m.d - m.b * m.c) > 1e-6, 'projection must stay invertible at pitch ' + pitch);
	}
});

test('malformed stored camera falls back cleanly to default', () => {
	for (const bad of [ '{broken', '[]', '{"yaw":"x","pitch":30,"zoom":1}', 'null', '' ]) {
		mem['zmesh.fp.view3d.camera.v1'] = bad;
		assert.strictEqual(fp.getView3DCamera(), null, 'bad camera JSON: ' + bad);
	}
	assert.deepStrictEqual(fp.isoMatrix(plan), fp.isoMatrix(plan));
});

test('yaw rotation actually changes projected room coordinates and reset restores default', () => {
	fp.resetView3DCamera();
	const m0 = fp.isoMatrix(plan);
	const p0 = fp.projectPoint(m0, 250, 180, 0);
	assert.strictEqual(fp.setView3DCamera({ yaw: 120, pitch: 35, zoom: 1 }), true);
	const p1 = fp.projectPoint(fp.isoMatrix(plan), 250, 180, 0);
	assert(Math.hypot(p1.x - p0.x, p1.y - p0.y) > 20, 'orbit must visibly rotate projected coordinates');
	assert.strictEqual(fp.resetView3DCamera(), true);
	assert.strictEqual(fp.getView3DCamera(), null);
	assert.deepStrictEqual(fp.isoMatrix(plan), m0, 'reset must restore exact default isometric matrix');
});

test('overview.js exposes button-only 3D camera controls', () => {
	const src = fs.readFileSync(path.join(__dirname, '..', 'htdocs', 'luci-static', 'resources', 'view', 'zmesh', 'overview.js'), 'utf8');
	for (const sym of [ 'zmesh-fp-cam-bar', 'zmesh-fp-cam-btn', 'yaw-left', 'yaw-right',
		'tilt-up', 'tilt-down', 'zoom-in', 'zoom-out', 'cam-reset', 'getView3DCamera', 'setView3DCamera' ]) {
		assert(src.includes(sym), 'overview.js missing ' + sym);
	}
	for (const forbidden of [ 'attachOrbitCamera', 'document.addEventListener(\'keydown\'',
		'addEventListener(\'wheel\'', 'addEventListener(\'contextmenu\'', 'clientToSvgPoint' ]) {
		assert(!src.includes(forbidden), 'overview.js still contains ' + forbidden);
	}
});

console.log(`Orbit camera suite: ${passed} passed, ${failed} failed`);
process.exit(failed ? 1 : 0);
