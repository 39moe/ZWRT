// SPDX-License-Identifier: GPL-2.0-only
// Offline regression tests for the button-controlled 3D orbit camera and the
// projection-aware slab base faces (review follow-up to PR #959).
// Run: node tests/floorplan_orbit_camera_test.js

'use strict';
const assert = require('assert');
const fs = require('fs');
const path = require('path');

let passed = 0, failed = 0;
function test(name, fn) {
	try { fn(); passed++; console.log('PASS ' + name); }
	catch (e) { failed++; console.error('FAIL ' + name + ' -> ' + (e && e.message ? e.message : e)); }
}

/* Minimal SVG DOM stub (same approach as floor_editor_iso_test.js). */
class El extends EventTarget {
	constructor(tag) {
		super();
		this.tagName = tag || 'g';
		this.attrs = {};
		this.children = [];
		this.parentNode = null;
		const self = this;
		this.classList = {
			_classes() { return String(self.attrs.class || '').split(/\s+/).filter(Boolean); },
			add(c) { const l = this._classes(); if (!l.includes(c)) l.push(c); self.attrs.class = l.join(' '); },
			remove(c) { self.attrs.class = this._classes().filter(x => x !== c); },
			contains(c) { return this._classes().includes(c); }
		};
	}
	setAttribute(k, v) { this.attrs[k] = String(v); }
	getAttribute(k) { return Object.prototype.hasOwnProperty.call(this.attrs, k) ? this.attrs[k] : null; }
	appendChild(el) {
		if (el && typeof el === 'object') {
			el.parentNode = this;
			this.children.push(el);
		}
		return el;
	}
	get childNodes() { return this.children; }
	matches(sel) {
		if (sel[0] === '.') {
			const cls = sel.slice(1).split('.');
			const own = String(this.attrs.class || '').split(/\s+/);
			return cls.every(c => own.includes(c));
		}
		return this.tagName === sel;
	}
	querySelectorAll(sel) {
		return this.children.flatMap(el => {
			if (!(el instanceof El)) return [];
			return (el.matches(sel) ? [el] : []).concat(el.querySelectorAll(sel));
		});
	}
	querySelector(sel) { return this.querySelectorAll(sel)[0] || null; }
}

function loadFloorplan() {
	const win = {
		localStorage: {
			getItem: k => (Object.prototype.hasOwnProperty.call(store, k) ? store[k] : null),
			setItem: (k, v) => { store[k] = String(v); },
			removeItem: k => { delete store[k]; }
		}
	};
	const doc = {
		createElementNS: (ns, tag) => new El(tag),
		createTextNode: (text) => ({ text: String(text) })
	};
	const src = fs.readFileSync(path.join(__dirname, '../htdocs/luci-static/resources/zmesh/floorplan.js'), 'utf8');
	const fp = new Function('baseclass', '_', 'window', 'document', 'L', 'rpc', 'ui', 'signal_ie', 'floorplan', src)(
		{ extend: o => o }, s => s, win, doc, {}, {}, {}, undefined, undefined);
	return fp;
}

const store = Object.create(null);
const fp = loadFloorplan();
const plan = { width: 1000, height: 680, rooms: [] };

function cornerBounds(m) {
	const pts = [ [ 0, 0 ], [ plan.width, 0 ], [ plan.width, plan.height ], [ 0, plan.height ] ]
		.map(([ x, y ]) => fp.projectPoint(m, x, y));
	const minU = Math.min(...pts.map(p => p.x)), maxU = Math.max(...pts.map(p => p.x));
	const minV = Math.min(...pts.map(p => p.y)), maxV = Math.max(...pts.map(p => p.y));
	return { minU, maxU, minV, maxV, pts };
}

function vCenter(m) {
	const b = cornerBounds(m);
	return (b.minV + b.maxV) / 2; // corner points already include m.f
}

function baseEdges(group) {
	return Array.from(group.querySelectorAll('polygon'))
		.filter(p => p.getAttribute('data-base-edge'))
		.map(p => p.getAttribute('data-base-edge'));
}

function templatePlan() {
	/* A fully normalised shipped template for artwork-level tests. */
	return fp.getTemplate('twobed');
}

test('default camera returns the upstream fixed 30-degree isometric matrix', () => {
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

test('CAM_DEFAULT reproduces the default matrix exactly (no jump entering camera)', () => {
	assert.strictEqual(fp.setView3DCamera({ yaw: 45, pitch: 30, zoom: 1, panX: 0, panY: 0 }), true);
	const m = fp.isoMatrix(plan);
	const m0 = (fp.resetView3DCamera(), fp.isoMatrix(plan));
	for (const k of [ 'a', 'b', 'c', 'd', 'e', 'f', 'wallH' ])
		assert(Math.abs(m[k] - m0[k]) < 1e-9, 'matrix.' + k + ' differs: ' + m[k] + ' vs ' + m0[k]);
});

test('first zoom after reset is a pure continuous scale (review finding 1)', () => {
	fp.resetView3DCamera();
	const m0 = fp.isoMatrix(plan);
	assert.strictEqual(fp.setView3DCamera({ zoom: 1.15 }), true);
	const m1 = fp.isoMatrix(plan);
	const ratio0 = m0.b / m0.a, ratio1 = m1.b / m1.a;
	assert(Math.abs(ratio1 - ratio0) < 1e-12,
		'b/a must stay constant on pure zoom: ' + ratio1 + ' vs ' + ratio0);
	assert(Math.abs(m1.a - 1.15 * m0.a) < 1e-9, 'zoom must scale a linearly');
	assert(Math.abs(m1.c - 1.15 * m0.c) < 1e-9 && Math.abs(m1.d - 1.15 * m0.d) < 1e-9,
		'zoom must scale c/d linearly');
	// Zoom in then out returns to the default matrix (roundtrip).
	assert.strictEqual(fp.setView3DCamera({ zoom: 1 }), true);
	const m2 = fp.isoMatrix(plan);
	for (const k of [ 'a', 'b', 'c', 'd', 'e', 'f' ])
		assert(Math.abs(m2[k] - m0[k]) < 1e-6, 'roundtrip.' + k + ' drifted');
	// The projected plan CENTER stays put: pure zoom must not jump the view.
	const c0 = vCenter(m0), c1 = vCenter(m1);
	assert(Math.abs(c1 - c0) < 15, 'first zoom must keep the plan centre stable: ' + c1 + ' vs ' + c0);
});

test('yaw wraps 360 degrees and pitch/zoom/pan are clamped', () => {
	assert.strictEqual(fp.setView3DCamera({ yaw: -30, pitch: 0, zoom: 0.1, panX: -9999, panY: 9999 }), true);
	assert.deepStrictEqual(fp.getView3DCamera(), { yaw: 330, pitch: 5, zoom: 0.4, panX: -900, panY: 900 });
	assert.strictEqual(fp.setView3DCamera({ yaw: 400, pitch: 120, zoom: 9, panX: 120, panY: -80 }), true);
	assert.deepStrictEqual(fp.getView3DCamera(), { yaw: 40, pitch: 45, zoom: 3, panX: 120, panY: -80 });
	assert.strictEqual(fp.setView3DCamera({ yaw: NaN, pitch: 1, zoom: 1 }), false);
	assert.strictEqual(fp.getView3DCamera().yaw, 40, 'invalid camera update must not corrupt stored state');
});

test('pan translates projection exactly and pitch extremes stay invertible', () => {
	fp.resetView3DCamera();
	assert.strictEqual(fp.setView3DCamera({ yaw: 100, pitch: 30, zoom: 1 }), true);
	const m1 = fp.isoMatrix(plan);
	assert.strictEqual(fp.setView3DCamera({ panX: 75, panY: -40 }), true);
	const m2 = fp.isoMatrix(plan);
	assert(Math.abs(m2.e - (m1.e + 75)) < 1e-6 && Math.abs(m2.f - (m1.f - 40)) < 1e-6,
		'pan must translate e/f by exact screen pixels');
	assert.strictEqual(fp.setView3DCamera({ panX: 0, panY: 0 }), true);
	assert.strictEqual(fp.setView3DCamera({ pitch: 45 }), true);
	const mTop = fp.isoMatrix(plan);
	assert(Math.abs(mTop.a * mTop.d - mTop.b * mTop.c) > 1e-9, 'top-down projection must stay invertible');
	assert(mTop.wallH < 12, 'top-down walls must flatten hard: ' + mTop.wallH);
	assert.strictEqual(fp.setView3DCamera({ pitch: 5 }), true);
	const mLow = fp.isoMatrix(plan);
	assert(Math.abs(mLow.a * mLow.d - mLow.b * mLow.c) > 1e-9, 'low oblique projection must stay invertible');
	assert(mLow.wallH > 28, 'low oblique walls must stay tall: ' + mLow.wallH);
});

test('orbit visibly rotates projected coordinates and reset restores default', () => {
	fp.resetView3DCamera();
	const m0 = fp.isoMatrix(plan);
	const p0 = fp.projectPoint(m0, 250, 180, 0);
	assert.strictEqual(fp.setView3DCamera({ yaw: 190, pitch: 22, zoom: 1 }), true);
	const p1 = fp.projectPoint(fp.isoMatrix(plan), 250, 180, 0);
	assert(Math.hypot(p1.x - p0.x, p1.y - p0.y) > 20, 'orbit must visibly rotate projected coordinates');
	assert.strictEqual(fp.resetView3DCamera(), true);
	assert.strictEqual(fp.getView3DCamera(), null);
	assert.deepStrictEqual(fp.isoMatrix(plan), m0, 'reset must restore the exact default matrix');
});

test('plan stays inside the viewBox at every azimuth (screen-visibility guard)', () => {
	fp.resetView3DCamera();
	for (const yaw of [ 0, 45, 90, 135, 180, 225, 270, 315 ]) {
		fp.setView3DCamera({ yaw: yaw, pitch: 30, zoom: 1 });
		const m = fp.isoMatrix(plan);
		const b = cornerBounds(m);
		assert(b.minV >= -20 && b.maxV <= plan.height + 20,
			'projected plan must stay vertically visible at yaw ' + yaw +
			': v range ' + Math.round(b.minV) + '..' + Math.round(b.maxV));
		assert(b.minU >= -20 && b.maxU <= plan.width + 20,
			'projected plan must stay horizontally visible at yaw ' + yaw +
			': u range ' + Math.round(b.minU) + '..' + Math.round(b.maxU));
	}
	fp.resetView3DCamera();
});

test('slab base faces follow rotated yaw (review finding 2)', () => {
	const p3 = templatePlan();
	// Default azimuth: the classic bottom + right faces (unchanged behaviour).
	const g0 = fp.buildBackgroundGroup(p3, { iso: true });
	assert.deepStrictEqual(baseEdges(g0).sort(), [ 'bottom', 'right' ].sort(),
		'default azimuth must keep the classic bottom/right base faces');
	// Half-circle rotation: the front faces must switch to the opposite edges.
	fp.setView3DCamera({ yaw: 225, pitch: 30, zoom: 1 });
	const g1 = fp.buildBackgroundGroup(p3, { iso: true });
	assert.deepStrictEqual(baseEdges(g1).sort(), [ 'left', 'top' ].sort(),
		'after a half-circle rotation the base faces must switch to top/left');
	// Quarter rotations pick the adjacent viewer-facing pair.
	fp.setView3DCamera({ yaw: 135, pitch: 30, zoom: 1 });
	const g2 = fp.buildBackgroundGroup(p3, { iso: true });
	assert.deepStrictEqual(baseEdges(g2).sort(), [ 'right', 'top' ].sort(),
		'at yaw=135 the front faces must be top/right');
	fp.resetView3DCamera();
});

test('iso room walls paint back-to-front by projected depth at any yaw', () => {
	const p3 = templatePlan();
	for (const yaw of [ 45, 135, 225, 315 ]) {
		fp.setView3DCamera({ yaw: yaw, pitch: 30, zoom: 1 });
		const g = fp.buildBackgroundGroup(p3, { iso: true });
		const walls = Array.from(g.querySelectorAll('.zmesh-fp-iso-wall'));
		assert(walls.length > 0, 'expected exterior walls at yaw ' + yaw);
		let prev = -Infinity;
		for (const w of walls) {
			const side = w.querySelector('.zmesh-fp-iso-wall-side');
			assert(side, 'wall group must contain a side face');
			const ys = (side.getAttribute('points') || '').split(' ')
				.map(pt => Number(pt.split(',')[1])).filter(Number.isFinite);
			const meanY = ys.reduce((s, v) => s + v, 0) / Math.max(ys.length, 1);
			assert(meanY >= prev - 2,
				'walls must be painted back-to-front at yaw ' + yaw + ': ' + meanY + ' after ' + prev);
			prev = meanY;
		}
	}
	fp.resetView3DCamera();
});

test('overview.js exposes button-only camera controls and no pointer hijacking', () => {
	const src = fs.readFileSync(path.join(__dirname, '..', 'htdocs', 'luci-static', 'resources', 'view', 'zmesh', 'overview.js'), 'utf8');
	for (const sym of [ 'zmesh-fp-cam-bar', 'zmesh-fp-cam-btn', 'yaw-left', 'yaw-right',
		'yaw-fine-left', 'yaw-fine-right',
		'pan-left', 'pan-up', 'pan-down', 'pan-right',
		'preset-top', 'preset-iso', 'preset-low',
		'tilt-up', 'tilt-down', 'zoom-in', 'zoom-out', 'fit-height', 'cam-reset',
		'getView3DCamera', 'setView3DCamera', 'applyView3DPreset',
		'zmesh-fp-cam-readout', 'zmesh-fp-cam-grp', 'zmesh-fp-grp-lbl',
		'zmesh-fp-cam-preset', 'aria-pressed', 'zmesh-btn zmesh-btn-sm',
		'_zmeshOrbitOpts', '_zmeshOrbitPanels', 'refresh3DProjection',
		'_zmeshSetActiveSvg', '_zmeshRefreshCoverage' ]) {
		assert(src.includes(sym), 'overview.js missing ' + sym);
	}
	for (const forbidden of [ 'attachOrbitCamera', "document.addEventListener('keydown'",
		"addEventListener('wheel'", "addEventListener('contextmenu'", 'clientToSvgPoint' ]) {
		assert(!src.includes(forbidden), 'overview.js must not contain ' + forbidden);
	}
});

test('camera is remembered per plan id and legacy v1 camera falls back', () => {
	fp.resetView3DCamera('twobed');
	fp.resetView3DCamera('studio');
	delete store['zmesh.fp.view3d.camera.v1'];
	assert.strictEqual(fp.setView3DCamera({ yaw: 100, pitch: 30, zoom: 1, panX: 0, panY: 0 }, 'twobed'), true);
	assert.strictEqual(fp.getView3DCamera('twobed').yaw, 100);
	assert.strictEqual(fp.getView3DCamera('studio'), null, 'another plan must not see twobed camera');
	assert.strictEqual(fp.setView3DCamera({ yaw: 200 }, 'studio'), true);
	assert.strictEqual(fp.getView3DCamera('studio').yaw, 200);
	assert.strictEqual(fp.getView3DCamera('twobed').yaw, 100, 'plan cameras must be independent');
	fp.resetView3DCamera('twobed');
	assert.strictEqual(fp.getView3DCamera('twobed'), null);
	assert.strictEqual(fp.getView3DCamera('studio').yaw, 200, 'reset must only clear one plan');
	// Legacy single-camera key acts as a fallback and is cleared by a reset.
	store['zmesh.fp.view3d.camera.v1'] = JSON.stringify({ yaw: 30, pitch: 30, zoom: 1 });
	assert.strictEqual(fp.setView3DCamera({ yaw: 300 }, 'emptyplan'), true);
	store['zmesh.fp.view3d.camera.v2'] = JSON.stringify({});
	const legacy = fp.getView3DCamera('emptyplan');
	assert(legacy && legacy.yaw === 30, 'legacy v1 camera must be used as fallback');
	fp.resetView3DCamera('emptyplan');
	assert(!store['zmesh.fp.view3d.camera.v1'], 'reset must clear the legacy camera key');
	assert.strictEqual(fp.getView3DCamera('emptyplan'), null);
	fp.resetView3DCamera('studio');
});

test('view presets cover iso/top/low and apply per plan', () => {
	fp.resetView3DCamera('twobed');
	const presets = fp.listView3DPresets();
	const byId = {};
	presets.forEach(p => { byId[p.id] = p; });
	assert(byId.iso && byId.top && byId.low, 'presets must include iso/top/low');
	assert.strictEqual(byId.iso.pitch, 30);
	assert.strictEqual(byId.top.pitch, 45);
	assert.strictEqual(byId.low.pitch, 10);
	assert.strictEqual(byId.iso.yaw, 45);
	assert.strictEqual(fp.applyView3DPreset('top', 'twobed'), true);
	let cam = fp.getView3DCamera('twobed');
	assert(cam && cam.yaw === 45 && cam.pitch === 45 && cam.zoom === 1 && cam.panX === 0 && cam.panY === 0);
	assert.strictEqual(fp.applyView3DPreset('bogus', 'twobed'), false);
	assert.strictEqual(fp.getView3DCamera('twobed').pitch, 45, 'unknown preset must not overwrite camera');
	assert.strictEqual(fp.applyView3DPreset('low', 'twobed'), true);
	assert.strictEqual(fp.getView3DCamera('twobed').pitch, 10);
	fp.resetView3DCamera('twobed');
});

test('camera styles and translations cover the v3 controls', () => {
	const css = fs.readFileSync(path.join(__dirname, '..', 'htdocs', 'luci-static', 'resources', 'zmesh', 'zmesh.css'), 'utf8');
	for (const sym of [ '.zmesh-fp-cam-btn', ':focus-visible', '.zmesh-fp-cam-grp', '.zmesh-fp-cam-readout',
		'.zmesh-fp-grp-lbl', '[aria-pressed="true"]' ])
		assert(css.includes(sym), 'zmesh.css missing ' + sym);
	const coarse = css.slice(css.indexOf('@media (pointer: coarse)'));
	assert(coarse.includes('.zmesh-fp-cam-btn'), 'coarse media query must include cam buttons');
	const po = fs.readFileSync(path.join(__dirname, '..', 'po', 'zh_Hans', 'zmesh.po'), 'utf8');
	for (const s of [ 'Pan 3D view left', 'Room zoom', '3D view angles and zoom',
		'Unable to save 3D view preference.', 'Expand or collapse 3D view height' ])
		assert(po.includes('msgid "' + s + '"'), 'PO missing ' + s);
	assert(!po.includes('msgid "Fit 3D view height"'), 'obsolete Fit 3D view height msgid must be removed');
});

test('overview.js camera buttons use lightweight projection refresh', () => {
	const src = fs.readFileSync(path.join(__dirname, '..', 'htdocs', 'luci-static', 'resources', 'view', 'zmesh', 'overview.js'), 'utf8');
	assert(src.includes('viewCtx.refresh3DProjection'),
		'transform camera buttons must route through viewCtx.refresh3DProjection');
	assert(/if\s*\(\s*viewCtx\s*&&\s*viewCtx\.refresh3DProjection\s*\)/.test(src) ||
		/if\s*\(\s*viewCtx\.refresh3DProjection\s*\)/.test(src),
		'mountContent may only remain as a guarded fallback: expect a refresh3DProjection guard before it');
});

console.log(`Orbit camera suite: ${passed} passed, ${failed} failed`);
process.exit(failed ? 1 : 0);
