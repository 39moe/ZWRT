// SPDX-License-Identifier: GPL-2.0-only
// Run with node tests/floorplan_drag_test.js from luci-app-zmesh.
'use strict';
const assert = require('assert');
const fs = require('fs');
const path = require('path');

class El extends EventTarget {
	constructor() {
		super();
		this.attrs = {};
		this.children = [];
		this.style = {};
		this.classList = { add() {}, remove() {}, toggle() {} };
	}
	setAttribute(k, v) { this.attrs[k] = v; }
	setAttributeNS(ns, k, v) { this.setAttribute(k, v); }
	getAttribute(k) { return this.attrs[k]; }
	appendChild(el) { el.parentNode = this; this.children.push(el); }
	removeChild(el) { this.children.splice(this.children.indexOf(el), 1); }
	createSVGPoint() { return {}; }
	getScreenCTM() { return null; }
	querySelectorAll(selector) {
		return this.children.flatMap(el => {
			const hit = (el.attrs.class || '').split(' ').includes(selector.slice(1));
			return (hit ? [el] : []).concat(el.querySelectorAll(selector));
		});
	}
	fire(type, args) { this.dispatchEvent(Object.assign(new Event(type), args)); }
}

const env = {
	window: Object.assign(new El(), {
		setTimeout(fn) { this.press = () => { this.press = null; fn(); }; return 1; },
		clearTimeout() { this.press = null; },
		luciOUI: { resolve() {} }
	}),
	document: { createElementNS: () => new El(), createTextNode: () => new El() },
	baseclass: { extend: o => o }, _: s => s, L: { resource: s => s },
	rpc: { declare: () => () => Promise.resolve({}) }
};
function load(file) {
	const src = fs.readFileSync(path.join(__dirname, '../htdocs/luci-static/resources/zmesh', file), 'utf8');
	return new Function(...Object.keys(env), src)(...Object.values(env));
}
const fp = env.floorplan = load('floorplan.js');
const api = load('api.js');
const win = env.window, moves = [], writes = [], menus = [];
fp.setPersistHandler(patch => writes.push(patch));
const plan = fp.getActivePlan();
const svg = api.renderMeshTopologySvg([{ node_id: 'root', role: 'controller' }], null, {
	layout: 'floorplan', plan,
	onRoomMoved(id, dx, dy) {
		moves.push([dx, dy]);
		assert(fp.translateEditableRoom(plan.id, id, dx, dy).ok);
	},
	onRoomAction: id => menus.push(id)
});
const hit = svg.querySelectorAll('.zmesh-fp-roomhit')[0];
const start = [hit.attrs.x, hit.attrs.y];
const a = { identifier: 0, clientX: 10, clientY: 10 };
const b = { ...a, clientX: 70 };
const other = { ...a, identifier: 8, clientY: 280 };
const down = () => hit.fire('touchstart', { touches: [a] });
const move = () => win.fire('touchmove', { touches: [b] });
const end = (type = 'touchend', last = b) => win.fire(type, { touches: [], changedTouches: [last] });
const mouse = (type, pt) => (type === 'pointerdown' ? hit : win).fire(type, { ...pt, pointerId: pt.identifier });
function clean() {
	assert(!api.isTopoDragging() && !win.press);
	assert.deepStrictEqual([hit.attrs.x, hit.attrs.y], start);
	assert.strictEqual(svg.querySelectorAll('.zmesh-fp-room-drag-ghost').length, 0);
}

(async () => {
	down(); end('touchend', a); clean();
	down(); move(); end('touchcancel'); clean();
	assert.strictEqual(moves.length, 0, 'touchcancel saved the room');
	mouse('pointerdown', a); mouse('pointermove', b); mouse('pointercancel', b); clean();
	assert.strictEqual(moves.length, 0, 'pointercancel saved the room');
	down(); move(); win.fire('touchstart', { touches: [b, other] }); clean();
	down(); move(); win.fire('touchmove', { touches: [other, b] }); clean();
	down(); move(); end('touchend', other); clean();
	down(); move(); win.fire('touchend', { touches: [b], changedTouches: [other] }); clean();
	down(); win.fire('touchstart', { touches: [a, other] }); clean();
	await new Promise(resolve => setImmediate(resolve));
	assert.deepStrictEqual([moves.length, writes.length, menus.length], [0, 0, 0]);
	down(); win.press(); end(); clean();
	assert.strictEqual(menus.length, 1);
	down(); move(); end(); clean();
	await new Promise(resolve => setImmediate(resolve));
	mouse('pointerdown', a); mouse('pointermove', b); mouse('pointerup', other);
	assert(api.isTopoDragging());
	mouse('pointerup', b); clean();
	await new Promise(resolve => setImmediate(resolve));
	assert.deepStrictEqual(moves, [[60, 0], [60, 0]]);
	assert.strictEqual(writes.length, 2);

	// Editor room drag cancellation (#911): abnormal interruptions restore pre-drag draft coords.
	const prevRaf = win.requestAnimationFrame, prevCaf = win.cancelAnimationFrame;
	let rafSeq = 1000;
	const rafJobs = new Map();
	win.requestAnimationFrame = fn => { const id = rafSeq++; rafJobs.set(id, fn); return id; };
	win.cancelAnimationFrame = id => { rafJobs.delete(id); };
	const flushEditorRaf = () => { const jobs = Array.from(rafJobs.values()); rafJobs.clear(); jobs.forEach(fn => fn(0)); };

	function runEditorCase(cancelType, beforeRaf) {
		let draft = [
			{ id: 'r1', name: 'R1', kind: 'living', mw: 3, mh: 3, mx: 0.49, my: 0.49, explicit: true },
			{ id: 'r2', name: 'R2', kind: 'bed', mw: 3, mh: 3, mx: 5, my: 5, explicit: true }
		];
		const tr = fp.editableLayoutTransformForRooms(draft, 'twobed');
		const svg = fp.buildEditorPreviewSvg(draft, 'twobed', { skipResolve: true, transform: tr });
		svg.getBoundingClientRect = () => ({ left: 0, top: 0, width: 1000, height: 680 });
		const stage = new El();
		stage.appendChild(svg);
		svg.parentElement = stage;
		let dragState = null;
		const ends = [];
		fp.attachEditorRoomDrag(svg, {
			onStart(rid) {
				const rm = draft.find(r => r.id === rid);
				dragState = { active: true, rid: rid, tr: tr, startMx: rm.mx, startMy: rm.my, moved: false };
			},
			onMove(rid, dxSvg, dySvg) {
				if (!dragState || dragState.rid !== rid) return;
				dragState.moved = true;
				const scale = Math.max(1, dragState.tr.scale);
				const nmx = Math.round((dragState.startMx + dxSvg / scale) * 100) / 100;
				const nmy = Math.round((dragState.startMy + dySvg / scale) * 100) / 100;
				draft = draft.map(r => r.id === rid ? Object.assign({}, r, { mx: nmx, my: nmy }) : r);
			},
			onEnd(rid, moved) {
				ends.push([rid, moved]);
				if (dragState && dragState.moved)
					draft = fp.resolveDraftRooms(draft, rid);
				dragState = null;
			}
		});
		const hit = svg.querySelectorAll('.zmesh-fp-editor-hit').find(h => h.getAttribute('data-editor-room-id') === 'r1');
		assert(hit, 'editor hit for r1');
		hit.fire('pointerdown', { clientX: 100, clientY: 100, button: 0, pointerId: 7 });
		win.fire('pointermove', { clientX: 180, clientY: 140, pointerId: 7 });
		if (!beforeRaf) flushEditorRaf();
		if (cancelType === 'pointerup') {
			win.fire('pointerup', { clientX: 180, clientY: 140, pointerId: 7 });
			// Browsers emit lostpointercapture after normal pointerup; must not roll back.
			stage.fire('lostpointercapture', { pointerId: 7 });
		} else if (cancelType === 'lostpointercapture') {
			stage.fire('lostpointercapture', { pointerId: 7 });
		} else if (cancelType === 'blur') {
			win.fire('blur', {});
		} else {
			win.fire(cancelType, { clientX: 180, clientY: 140, pointerId: 7 });
		}
		// Save action commits whatever draft currently holds.
		const saved = draft.map(r => ({ id: r.id, mx: r.mx, my: r.my }));
		return { saved: saved, ends: ends };
	}

	for (const ct of ['pointercancel', 'lostpointercapture', 'blur']) {
		for (const beforeRaf of [true, false]) {
			const res = runEditorCase(ct, beforeRaf);
			assert.deepStrictEqual([res.saved[0].mx, res.saved[0].my], [0.49, 0.49], ct + ' beforeRaf=' + beforeRaf + ' moved saved room');
			assert.deepStrictEqual(res.ends, [['r1', false]], ct + ' should end once with moved=false');
		}
	}
	for (const beforeRaf of [true, false]) {
		const res = runEditorCase('pointerup', beforeRaf);
		assert.notDeepStrictEqual([res.saved[0].mx, res.saved[0].my], [0.49, 0.49], 'normal pointerup must keep new position');
		assert.deepStrictEqual(res.ends, [['r1', true]], 'normal pointerup ends once with moved=true');
	}
	win.requestAnimationFrame = prevRaf;
	win.cancelAnimationFrame = prevCaf;

	console.log('PASS floor plan room drag, cancellation, multi-touch and persistence');
})().catch(err => { console.error(err); process.exit(1); });
