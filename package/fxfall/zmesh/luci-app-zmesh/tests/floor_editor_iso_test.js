// SPDX-License-Identifier: GPL-2.0-only
// Run with node tests/floor_editor_iso_test.js from luci-app-zmesh.
'use strict';

const assert = require('assert');
const fs = require('fs');
const path = require('path');

let passed = 0;
function pass(name) {
	passed++;
	console.log('PASS ' + name);
}

class El extends EventTarget {
	constructor(tag) {
		super();
		this.tagName = tag || 'g';
		this.attrs = {};
		this.children = [];
		this.parentNode = null;
		this.style = {};
		this._ctm = null;
		this._rect = null;
		const self = this;
		this.classList = {
			_classes() { return String(self.attrs.class || '').split(/\s+/).filter(Boolean); },
			add(c) { const l = this._classes(); if (!l.includes(c)) l.push(c); self.attrs.class = l.join(' '); },
			remove(c) { self.attrs.class = this._classes().filter(x => x !== c).join(' '); },
			contains(c) { return this._classes().includes(c); },
			toggle(c) { this.contains(c) ? this.remove(c) : this.add(c); }
		};
	}
	setAttribute(k, v) { this.attrs[k] = String(v); }
	setAttributeNS(ns, k, v) { this.setAttribute(k, v); }
	getAttribute(k) { return Object.prototype.hasOwnProperty.call(this.attrs, k) ? this.attrs[k] : null; }
	removeAttribute(k) { delete this.attrs[k]; }
	appendChild(el) {
		if (el && typeof el === 'object') {
			el.parentNode = this;
			this.children.push(el);
		}
		return el;
	}
	removeChild(el) {
		const i = this.children.indexOf(el);
		if (i >= 0) this.children.splice(i, 1);
		return el;
	}
	get childNodes() { return this.children; }
	get parentElement() { return this.parentNode instanceof El ? this.parentNode : null; }
	createSVGPoint() { return {}; }
	getScreenCTM() { return this._ctm; }
	getBoundingClientRect() { return this._rect || { left: 0, top: 0, width: 1000, height: 680 }; }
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
	querySelector(sel) {
		return this.querySelectorAll(sel)[0] || null;
	}
	fire(type, args) {
		const ev = Object.assign(new Event(type, { cancelable: true }), args || {});
		this.dispatchEvent(ev);
	}
}

function textOf(el) {
	if (!el || !(el instanceof El)) return el && el.text ? el.text : '';
	return el.children.map(c => (c instanceof El ? textOf(c) : String(c.text || ''))).join('');
}

function escapeXml(s) {
	return String(s).replace(/&/g, '&amp;').replace(/</g, '&lt;').replace(/>/g, '&gt;').replace(/"/g, '&quot;');
}

function serialize(el) {
	if (!(el instanceof El)) return escapeXml(el.text || '');
	const attrs = Object.keys(el.attrs).map(k => ` ${k}="${escapeXml(el.attrs[k])}"`).join('');
	return `<${el.tagName}${attrs}>${el.children.map(serialize).join('')}</${el.tagName}>`;
}

function loadFloorplan() {
	const rafQueue = new Map();
	let rafSeq = 1;
	const store = Object.create(null);
	const win = Object.assign(new EventTarget(), {
		localStorage: {
			getItem: k => (Object.prototype.hasOwnProperty.call(store, k) ? store[k] : null),
			setItem: (k, v) => { store[k] = String(v); },
			removeItem: k => { delete store[k]; }
		},
		setTimeout: (fn) => { const id = rafSeq++; rafQueue.set(id, fn); return id; },
		clearTimeout: (id) => { rafQueue.delete(id); },
		requestAnimationFrame: (fn) => { const id = rafSeq++; rafQueue.set(id, fn); return id; },
		cancelAnimationFrame: (id) => { rafQueue.delete(id); },
		luciOUI: { resolve() {} },
		flushRaf() {
			const jobs = Array.from(rafQueue.entries());
			rafQueue.clear();
			jobs.forEach(([, fn]) => fn(0));
		}
	});
	const doc = {
		createElementNS: (ns, tag) => new El(tag),
		createTextNode: (text) => ({ text: String(text) })
	};
	const env = {
		window: win,
		document: doc,
		baseclass: { extend: o => o },
		_: s => s,
		L: { resource: s => s },
		rpc: { declare: () => () => Promise.resolve({}) }
	};
	const src = fs.readFileSync(path.join(__dirname, '../htdocs/luci-static/resources/zmesh/floorplan.js'), 'utf8');
	const fp = new Function(...Object.keys(env), src)(...Object.values(env));
	return { fp, win };
}

const { fp, win } = loadFloorplan();
const planId = 'twobed';
const basePlan = fp.getActivePlan();
const W = basePlan.width, H = basePlan.height;

function makeDraft() {
	return [
		{ id: 'living', name: 'Living & <Room>', nameNum: '', kind: 'living', mw: 4.2, mh: 3.8, mx: 0, my: 0, explicit: true },
		{ id: 'bed', name: 'Bedroom', nameNum: '', kind: 'bed', mw: 3.2, mh: 3.0, mx: 4.4, my: 0.2, explicit: true },
		{ id: 'kitchen', name: 'Kitchen', nameNum: '', kind: 'kitchen', mw: 2.6, mh: 2.6, mx: 0.2, my: 4.2, explicit: true }
	];
}

function makeStage(svg, scale) {
	const stage = new El('div');
	const vb = String(svg.getAttribute('viewBox')).split(/\s+/).map(Number);
	svg._rect = { left: 0, top: 0, width: vb[2] * scale, height: vb[3] * scale };
	stage.appendChild(svg);
	return stage;
}

function runDrag(svg, rid, screenDx, screenDy, opts) {
	opts = opts || {};
	const calls = { start: [], move: [], end: [] };
	fp.attachEditorRoomDrag(svg, {
		onStart: id => calls.start.push(id),
		onMove: (id, dx, dy) => calls.move.push([id, dx, dy]),
		onEnd: (id, moved) => calls.end.push([id, moved])
	});
	const hit = svg.querySelectorAll('.zmesh-fp-editor-hit').find(h => h.getAttribute('data-editor-room-id') === rid);
	assert(hit, 'hit element must exist for room ' + rid);
	hit.fire('pointerdown', { clientX: 100, clientY: 200, button: 0, pointerId: 7 });
	win.dispatchEvent(Object.assign(new Event('pointermove', { cancelable: true }), { clientX: 100 + screenDx, clientY: 200 + screenDy, pointerId: 7 }));
	win.flushRaf();
	win.dispatchEvent(Object.assign(new Event('pointerup', { cancelable: true }), { clientX: 100 + screenDx, clientY: 200 + screenDy, pointerId: 7 }));
	return calls;
}

// 1. Default / iso:false stays 2D
{
	const draft = makeDraft();
	const svgDefault = fp.buildEditorPreviewSvg(draft, planId, { skipResolve: true });
	const svg2d = fp.buildEditorPreviewSvg(draft, planId, { skipResolve: true, iso: false });
	assert.strictEqual(svgDefault.tagName, 'svg');
	assert.strictEqual(svgDefault.getAttribute('data-iso'), null);
	assert.strictEqual(svg2d.getAttribute('data-iso'), null);
	assert.strictEqual(svgDefault.querySelectorAll('.zmesh-fp-editor-hit').length, draft.length);
	const hit = svgDefault.querySelectorAll('.zmesh-fp-editor-hit')[0];
	assert.strictEqual(hit.getAttribute('transform'), null);
	pass('default and iso:false editor preview remain 2D');
}

// 2. iso:true structure, labels and markup safety
{
	const draft = makeDraft();
	const svg = fp.buildEditorPreviewSvg(draft, planId, { iso: true, skipResolve: true });
	assert.strictEqual(svg.tagName, 'svg');
	assert.strictEqual(svg.getAttribute('viewBox'), `0 0 ${W} ${H}`);
	assert.strictEqual(svg.getAttribute('data-iso'), '1');
	const hits = svg.querySelectorAll('.zmesh-fp-editor-hit');
	assert.strictEqual(hits.length, draft.length);
	hits.forEach(h => {
		assert(h.getAttribute('data-editor-room-id'));
		assert(h.getAttribute('data-room-id'));
	});
	const hitLayer = svg.querySelector('.zmesh-fp-editor-hits');
	assert(/^matrix\(/.test(String(hitLayer.getAttribute('transform'))));
	assert(svg.querySelectorAll('.zmesh-fp-iso-wall').length > 0, '3D walls rendered');
	assert(svg.querySelectorAll('.zmesh-fp-roomfill').length === draft.length, 'room colour blocks rendered');

	const m = fp.isoMatrix(basePlan);
	const layer = svg.querySelector('.zmesh-fp-label-layer');
	assert(layer, 'label layer exists');
	const labels = layer.querySelectorAll('.zmesh-fp-label');
	assert.strictEqual(labels.length, draft.length);
	labels.forEach(l => {
		assert.strictEqual(l.getAttribute('transform'), null, 'label text must not be matrix-rotated');
		assert(Number.isFinite(Number(l.getAttribute('x'))) && Number.isFinite(Number(l.getAttribute('y'))));
	});
	const firstGroup = layer.querySelectorAll('.zmesh-fp-label-group')[0];
	const firstRoomHit = hits[0];
	const mx = Number(firstRoomHit.getAttribute('x')) + Number(firstRoomHit.getAttribute('width')) / 2;
	const my = Number(firstRoomHit.getAttribute('y')) + Number(firstRoomHit.getAttribute('height')) / 2;
	const expected = fp.projectPoint(m, mx, my, 0);
	assert(Math.abs(Number(firstGroup.getAttribute('data-anchor-x')) - expected.x) < 0.2);
	assert(Math.abs(Number(firstGroup.getAttribute('data-anchor-y')) - expected.y) < 0.2);

	const serialized = serialize(svg);
	assert(serialized.startsWith('<svg '));
	assert(serialized.includes('&lt;Room&gt;') && serialized.includes('&amp;'), 'XML special chars escaped');
	assert(!/<Room>/.test(serialized));
	assert.strictEqual(svg.querySelectorAll('script').length, 0);

	const nonInteractive = fp.buildEditorPreviewSvg(draft, planId, { iso: true, interactive: false, skipResolve: true });
	assert.strictEqual(nonInteractive.querySelectorAll('.zmesh-fp-editor-hit').length, 0);
	pass('iso:true editor preview renders iso walls, fills, matrix hits and upright labels');
}

// 3. 3D drag: screen movement mapped back to plan coordinates (isoMatrix inverse fallback)
{
	const draft = makeDraft();
	const svg = fp.buildEditorPreviewSvg(draft, planId, { iso: true, skipResolve: true });
	makeStage(svg, 1); // scale = 1
	const m = fp.isoMatrix(basePlan);
	const firstId = draft[0].id;

	// Move screen along projected plan +x axis: expect pure positive plan dx, dy ~ 0
	const len = 80;
	const sxX = m.a * len, syX = m.b * len;
	const c1 = runDrag(svg, firstId, sxX, syX);
	assert.strictEqual(c1.start.length, 1);
	assert.strictEqual(c1.start[0], firstId);
	assert.strictEqual(c1.end.length, 1);
	assert.deepStrictEqual(c1.end[0], [firstId, true]);
	assert.strictEqual(c1.move.length, 1);
	const [rid1, dx1, dy1] = c1.move[0];
	assert.strictEqual(rid1, firstId);
	assert(Math.abs(dx1 - len) < 0.5 && Math.abs(dy1) < 0.5, `projected +x drag maps to plan dx, got ${dx1}, ${dy1}`);

	// Move screen along projected plan +y axis
	const sxY = m.c * len, syY = m.d * len;
	const c2 = runDrag(svg, firstId, sxY, syY);
	const [, dx2, dy2] = c2.move[0];
	assert(Math.abs(dx2) < 0.5 && Math.abs(dy2 - len) < 0.5, `projected +y drag maps to plan dy, got ${dx2}, ${dy2}`);

	// Pure screen right-down diagonal also moves right-down on screen after forward projection
	const sxD = 60, syD = 45;
	const c3 = runDrag(svg, firstId, sxD, syD);
	const [, dx3, dy3] = c3.move[0];
	const forward = fp.projectPoint({ a: m.a, b: m.b, c: m.c, d: m.d, e: 0, f: 0 }, dx3, dy3, 0);
	assert(Math.abs(forward.x - sxD) < 0.01 && Math.abs(forward.y - syD) < 0.01);

	// With screenScale != 1 (rendered width 500 vs viewBox 1000)
	const svgScaled = fp.buildEditorPreviewSvg(draft, planId, { iso: true, skipResolve: true });
	makeStage(svgScaled, 0.5);
	const c4 = runDrag(svgScaled, firstId, sxX * 0.5, syX * 0.5);
	assert(Math.abs(c4.move[0][1] - len) < 0.5 && Math.abs(c4.move[0][2]) < 0.5);
	pass('3D drag maps screen deltas through inverse isoMatrix and screenScale');
}

// 4. 3D drag: getScreenCTM preferred when available
{
	const draft = makeDraft();
	const svg = fp.buildEditorPreviewSvg(draft, planId, { iso: true, skipResolve: true });
	makeStage(svg, 1);
	const m = fp.isoMatrix(basePlan);
	const scale = 1.5, tx = 40, ty = -25;
	const ctm = { a: m.a * scale, b: m.b * scale, c: m.c * scale, d: m.d * scale, e: tx, f: ty };
	svg.querySelectorAll('.zmesh-fp-editor-hit').forEach(h => { h._ctm = ctm; });
	const targetDx = 55, targetDy = -35;
	const sx = (ctm.a * targetDx + ctm.c * targetDy);
	const sy = (ctm.b * targetDx + ctm.d * targetDy);
	const c = runDrag(svg, draft[1].id, sx, sy);
	assert.strictEqual(c.move.length, 1);
	assert(Math.abs(c.move[0][1] - targetDx) < 1e-6 && Math.abs(c.move[0][2] - targetDy) < 1e-6);
	pass('3D drag uses inverse getScreenCTM when available');
}

// 5. 2D drag unchanged numerically
{
	const draft = makeDraft();
	const svg = fp.buildEditorPreviewSvg(draft, planId, { skipResolve: true });
	makeStage(svg, 0.5);
	const c = runDrag(svg, draft[0].id, 30, -15);
	assert.strictEqual(c.move.length, 1);
	assert.strictEqual(c.move[0][0], draft[0].id);
	assert(Math.abs(c.move[0][1] - 60) < 1e-9 && Math.abs(c.move[0][2] - -30) < 1e-9);
	assert.deepStrictEqual(c.end[0], [draft[0].id, true]);
	pass('2D drag delta and callbacks unchanged');
}

// 6. Multi-floor count, clamping, active index and replaceFloors
{
	const items = [
		{ name: 'Ground', planId: 'twobed', heightM: 3, slab: 'concrete' },
		{ name: 'First', planId: 'onebed', heightM: 3.2, slab: 'wood' }
	];
	const rep = fp.replaceFloors(items, 1);
	assert.strictEqual(rep.items.length, 2);
	assert.strictEqual(rep.active, 1);
	assert.strictEqual(fp.getActiveFloorIndex(), 1);
	assert.strictEqual(fp.getActiveFloor().name, 'First');
	assert.strictEqual(fp.getPlanId(), 'onebed');

	assert.strictEqual(fp.adjustFloorCount(3).items.length, 3);
	assert.strictEqual(fp.adjustFloorCount(1).items.length, 1);
	assert.strictEqual(fp.adjustFloorCount(3).items.length, 3);
	assert.strictEqual(fp.adjustFloorCount(6).items.length, 6);
	const f16 = fp.adjustFloorCount(16);
	assert.strictEqual(f16.items.length, 16);
	assert.strictEqual(fp.adjustFloorCount(99).items.length, 16, 'upper bound 16');
	assert.strictEqual(fp.addFloor({ name: 'Extra' }).items.length, 16, 'addFloor respects 16');
	assert.strictEqual(fp.adjustFloorCount(0).items.length, 1, 'lower bound 1');
	assert.strictEqual(fp.adjustFloorCount(-7).items.length, 1);
	assert.strictEqual(fp.adjustFloorCount(4).items.length, 4);

	fp.setActiveFloor(3);
	let reduced = fp.adjustFloorCount(2);
	assert.strictEqual(reduced.items.length, 2);
	assert(reduced.active >= 0 && reduced.active < reduced.items.length);
	fp.setActiveFloor(1);
	reduced = fp.adjustFloorCount(1);
	assert.strictEqual(reduced.active, 0);
	assert.strictEqual(fp.getActiveFloorIndex(), 0);
	assert.deepStrictEqual(fp.getActiveFloor(), reduced.items[0]);

	// removeFloor keeps active index valid
	fp.adjustFloorCount(5);
	fp.setActiveFloor(4);
	const afterRemove = fp.removeFloor(4);
	assert(afterRemove.active >= 0 && afterRemove.active < afterRemove.items.length);

	// replaceFloors caps at 16 and clamps out-of-range active
	const many = Array.from({ length: 20 }, (_, i) => ({ name: `${i + 1}F`, planId: 'studio', heightM: 2.5, slab: 'open' }));
	const capped = fp.replaceFloors(many, 50);
	assert.strictEqual(capped.items.length, 16);
	assert(capped.active >= 0 && capped.active < capped.items.length);
	pass('multi-floor adjustFloorCount/replaceFloors limits, clamping and active index');
}

// 7. Bidi / control characters stripped from room and floor names
{
	const dirty = 'Bad\u202e\u202a\u200b\u0000\u001f\u007f\ufeff\u2066Room';
	const nr = fp.normalizeRoom({ id: 'living', name: dirty, mw: 3, mh: 3 }, 0);
	assert(!/[\u0000-\u001f\u007f\u200b-\u200f\u202a-\u202e\u2066-\u2069\ufeff]/.test(nr.name), 'room name stripped of bidi/control');
	assert(nr.name.length > 0 && nr.name.length <= 40);

	const floorClean = fp.replaceFloors([{ name: '1\u202eF\u0000\u2069', planId: 'twobed' }], 0);
	assert.strictEqual(floorClean.items[0].name, '1F');
	fp.updateFloor(0, { name: '\u202e\u0000\u200b' });
	assert.strictEqual(fp.listFloors().items[0].name, '1F', 'all-control name falls back to previous clean name');
	pass('room and floor names strip bidi and control characters');
}

console.log(`floor_editor_iso_test: ${passed} passed`);
