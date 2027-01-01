// SPDX-License-Identifier: GPL-2.0-only
// Offline regression tests for floorplan importState atomicity, persist retries,
// DSATUR corridor tone assignment, editor drag cancellation and image limits.
// Run from luci-app-zmesh: node tests/test_floor_import_state.js
'use strict';

const assert = require('node:assert').strict;
const fs = require('fs');
const path = require('path');

const SRC = fs.readFileSync(path.join(__dirname, '..', 'htdocs', 'luci-static', 'resources', 'zmesh', 'floorplan.js'), 'utf8');

let passed = 0, failed = 0;
async function test(name, fn) {
	try {
		await fn();
		passed++;
		console.log('PASS ' + name);
	} catch (e) {
		failed++;
		console.error('FAIL ' + name + ' - ' + (e && e.stack || e));
	}
}

function flushMicrotasks() {
	let p = Promise.resolve();
	for (let i = 0; i < 16; i++) p = p.then(() => undefined);
	return p;
}

function makeFakeTimers() {
	let seq = 1;
	const timers = new Map();
	return {
		origSet: null,
		origClear: null,
		install() {
			this.origSet = global.setTimeout;
			this.origClear = global.clearTimeout;
			global.setTimeout = (fn, ms) => {
				const t = { id: seq++, fn: fn, ms: ms, unref() {} };
				timers.set(t.id, t);
				return t;
			};
			global.clearTimeout = (t) => {
				if (t && typeof t === 'object') timers.delete(t.id);
				else timers.delete(t);
			};
		},
		restore() {
			global.setTimeout = this.origSet;
			global.clearTimeout = this.origClear;
			timers.clear();
		},
		count() { return timers.size; },
		runAll() {
			const list = Array.from(timers.values());
			timers.clear();
			list.forEach(t => t.fn());
		}
	};
}

class El extends EventTarget {
	constructor(tag) {
		super();
		this.tagName = tag || 'g';
		this.attrs = {};
		this.children = [];
		this.parentNode = null;
		this.style = {};
		const self = this;
		this.classList = {
			_classes() { return String(self.attrs.class || '').split(/\s+/).filter(Boolean); },
			add(c) { const l = this._classes(); if (!l.includes(c)) l.push(c); self.attrs.class = l.join(' '); },
			remove(c) { self.attrs.class = this._classes().filter(x => x !== c).join(' '); },
			contains(c) { return this._classes().includes(c); }
		};
	}
	setAttribute(k, v) { this.attrs[k] = String(v); }
	setAttributeNS(ns, k, v) { this.setAttribute(k, v); }
	getAttribute(k) { return Object.prototype.hasOwnProperty.call(this.attrs, k) ? this.attrs[k] : null; }
	appendChild(el) { el.parentNode = this; this.children.push(el); return el; }
	get parentElement() { return this.parentNode instanceof El ? this.parentNode : null; }
	getBoundingClientRect() { return this._rect || { left: 0, top: 0, width: 1000, height: 680 }; }
	getScreenCTM() { return null; }
	matches(sel) {
		if (sel[0] === '.') return String(this.attrs.class || '').split(/\s+/).includes(sel.slice(1));
		return this.tagName === sel;
	}
	querySelectorAll(sel) {
		return this.children.flatMap(el => {
			if (!(el instanceof El)) return [];
			return (el.matches(sel) ? [el] : []).concat(el.querySelectorAll(sel));
		});
	}
	querySelector(sel) { return this.querySelectorAll(sel)[0] || null; }
	fire(type, args) {
		this.dispatchEvent(Object.assign(new Event(type, { cancelable: true }), args || {}));
	}
}

function loadFloorplan(extra) {
	const opts = extra || {};
	const rafQueue = new Map();
	let rafSeq = 1;
	const localMem = Object.create(null);
	const win = Object.assign(new EventTarget(), {
		localStorage: {
			getItem: k => (Object.prototype.hasOwnProperty.call(localMem, k) ? localMem[k] : null),
			setItem: (k, v) => { localMem[k] = String(v); },
			removeItem: k => { delete localMem[k]; }
		},
		requestAnimationFrame: fn => { const id = rafSeq++; rafQueue.set(id, fn); return id; },
		cancelAnimationFrame: id => { rafQueue.delete(id); },
		luciOUI: { resolve() {} }
	});
	const doc = {
		createElementNS: (ns, tag) => new El(tag),
		createElement: tag => new El(tag),
		createTextNode: t => ({ text: String(t) })
	};
	const env = Object.assign({
		window: win,
		document: doc,
		baseclass: { extend: o => o },
		_: s => s,
		L: { resource: s => s },
		rpc: { declare: () => () => Promise.resolve({}) }
	}, opts.env || {});
	// Expose a storeSet wrapper/reset hook purely inside this test harness.
	const src = SRC.replace('return baseclass.extend({',
		'var __origStoreSetRef = storeSet;\nreturn baseclass.extend({' +
		'\n\t__wrapStoreSet: function(fn) { storeSet = fn(__origStoreSetRef); },' +
		'\n\t__resetStoreSet: function() { storeSet = __origStoreSetRef; },');
	const fp = new Function('baseclass', '_', 'window', 'document', 'L', 'rpc', src)(
		env.baseclass, env._, env.window, env.document, env.L, env.rpc);
	return {
		fp: fp,
		win: env.window,
		localMem: localMem,
		flushRaf() {
			const jobs = Array.from(rafQueue.values());
			rafQueue.clear();
			jobs.forEach(fn => fn(0));
		}
	};
}

const KEYS = {
	MODE: 'zmesh.topo.layout.v1',
	PLAN: 'zmesh.fp.plan.v1',
	POS: 'zmesh.fp.pos.v2',
	CUSTOM: 'zmesh.fp.custom.v1',
	EDIT: 'zmesh.fp.edit.v1',
	FLOORS: 'zmesh.fp.floors.v1'
};

function validImport(overrides) {
	return Object.assign({
		format: 'zmesh-floorplan',
		version: 1,
		layoutMode: 'floorplan',
		planId: 'twobed',
		coverage: false,
		positions: {},
		edits: {}
	}, overrides || {});
}

(async () => {
	// 1. Prototype pollution rejection / sanitisation (object and JSON string input).
	await test('importState rejects prototype pollution keys without polluting Object.prototype', async () => {
		const { fp } = loadFloorplan();
		fp.setPersistHandler(() => ({ ok: true }));
		const beforePlan = fp.storeGet(KEYS.PLAN);
		const topMal = JSON.parse('{"format":"zmesh-floorplan","version":1,"planId":"twobed","__proto__":{"polluted":true}}');
		assert.throws(() => fp.importState(topMal), /Unsupported floor plan configuration file/);
		assert.throws(() => fp.importState(JSON.stringify(topMal)), /Unsupported floor plan configuration file/);
		assert.throws(() => fp.importState('{not valid json /etc/zmesh/secret'), /Unsupported floor plan configuration file/);

		const nestedMapMal = JSON.parse('{"format":"zmesh-floorplan","version":1,"positions":{"constructor":{"x":0.1,"y":0.2}},"edits":{"__proto__":{"polluted":true}}}');
		assert.throws(() => fp.importState(nestedMapMal), /Unsupported floor plan configuration file/);

		const ctorMal = JSON.parse('{"format":"zmesh-floorplan","version":1,"constructor":{"polluted":true}}');
		assert.throws(() => fp.importState(ctorMal), /Unsupported floor plan configuration file/);

		// Deeply nested device position __proto__ entries are stripped by position sanitisers.
		const deepMal = JSON.parse('{"format":"zmesh-floorplan","version":1,"planId":"twobed","positions":{"twobed":{"__proto__":{"polluted":true},"node-1":{"x":0.3,"y":0.4}}}}');
		const res = fp.importState(JSON.stringify(deepMal));
		assert.strictEqual(res.planId, 'twobed');
		const savedPos = JSON.parse(fp.storeGet(KEYS.POS));
		assert.deepStrictEqual(Object.keys(savedPos.twobed), ['node-1']);
		assert.strictEqual(savedPos.twobed['node-1'].x, 0.3);
		assert.strictEqual(({}).polluted, undefined, 'Object.prototype must stay unpolluted');
		assert.strictEqual(fp.storeGet(KEYS.PLAN), 'twobed');
		assert(beforePlan === null || typeof beforePlan === 'string');
		await flushMicrotasks();
	});

	// 2a. importState success path writes floors and layoutMode consistently (stored == memory == returned).
	await test('importState success persists floors, planId and layoutMode consistently', async () => {
		const { fp } = loadFloorplan();
		fp.setPersistHandler(() => ({ ok: true }));
		fp.setLayoutMode('topology');
		const floors = {
			active: 1,
			items: [
				{ idNum: 1, name: '1F', planId: 'twobed', heightM: 3, slab: 'concrete' },
				{ idNum: 2, name: '2F', planId: 'onebed', heightM: 3, slab: 'wood' }
			]
		};
		const res = fp.importState(validImport({ layoutMode: 'topology', planId: 'studio', floors: floors }));
		assert.strictEqual(res.layoutMode, 'topology');
		assert.strictEqual(fp.getLayoutMode(), 'topology');
		assert.strictEqual(fp.storeGet(KEYS.MODE), 'topology');
		assert.strictEqual(res.planId, 'onebed');
		assert.strictEqual(fp.getPlanId(), 'onebed');
		const storedFloors = JSON.parse(fp.storeGet(KEYS.FLOORS));
		assert.strictEqual(storedFloors.active, 1);
		assert.strictEqual(storedFloors.items.length, 2);
		assert.strictEqual(storedFloors.items[1].planId, 'onebed');

		// Round-trip keeps topology and floorplan modes identical in storage, memory and return value.
		for (const mode of ['topology', 'floorplan']) {
			fp.setLayoutMode(mode);
			const exp = fp.exportState();
			const r = fp.importState(exp);
			assert.strictEqual(r.layoutMode, mode);
			assert.strictEqual(fp.getLayoutMode(), mode);
			assert.strictEqual(fp.storeGet(KEYS.MODE), mode);
		}
		await flushMicrotasks();
	});

	// 2b. importState rollback restores FLOORS_KEY, MODE_KEY and every tracked key on partial failure.
	await test('importState mid-write failures roll back all tracked keys and layoutMode completely', async () => {
		for (const failSpec of [
			{ key: KEYS.FLOORS, mode: 'return-false' },
			{ key: KEYS.PLAN, mode: 'throw' },
			{ key: KEYS.MODE, mode: 'return-false' }
		]) {
			const { fp } = loadFloorplan();
			fp.setPersistHandler(() => ({ ok: true }));
			// Seed pre-import state: custom image present, topology layout, existing floors.
			fp.storeSet(KEYS.CUSTOM, JSON.stringify({ dataUrl: 'data:image/png;base64,QUJD', name: 'old', aspect: 0.72 }));
			fp.setLayoutMode('topology');
			fp.storeSet(KEYS.FLOORS, JSON.stringify({ active: 0, items: [{ idNum: 9, name: 'OldF', planId: 'studio', heightM: 2.8, slab: 'wood' }] }));
			fp.storeSet(KEYS.POS, JSON.stringify({ old: { n1: { x: 0.2, y: 0.2 } } }));
			fp.storeSet(KEYS.EDIT, JSON.stringify({}));
			fp.storeSet(KEYS.PLAN, 'studio');
			await flushMicrotasks(); // drain initial writes so PENDING_SET is clean

			const allKeys = [KEYS.CUSTOM, KEYS.POS, KEYS.EDIT, KEYS.PLAN, KEYS.MODE, KEYS.FLOORS];
			const before = {};
			allKeys.forEach(k => { before[k] = fp.storeGet(k); });

			fp.__wrapStoreSet(orig => function(k, v) {
				if (k === failSpec.key) {
					if (failSpec.mode === 'throw')
						throw new Error('Quota exceeded at /etc/zmesh/topology_ui.json');
					return false;
				}
				return orig(k, v);
			});

			const attempt = validImport({
				custom: { dataUrl: 'data:image/png;base64,REVG', name: 'newimg', aspect: 0.8 },
				planId: 'onebed',
				layoutMode: 'floorplan',
				floors: { active: 0, items: [{ idNum: 1, name: 'New1F', planId: 'twobed', heightM: 3, slab: 'concrete' }] },
				positions: { twobed: { node9: { x: 0.7, y: 0.7 } } }
			});
			let err = null;
			try { fp.importState(attempt); } catch (e) { err = e; }
			assert(err, 'importState must throw on write failure ' + JSON.stringify(failSpec));
			assert(!/\/etc\/|topology_ui|Quota exceeded/.test(err.message), 'error must not leak paths or raw cause: ' + err.message);
			assert(/storage is full/.test(err.message));

			fp.__resetStoreSet();
			allKeys.forEach(k => assert.strictEqual(fp.storeGet(k), before[k], 'key not restored: ' + k));
			assert.strictEqual(fp.getLayoutMode(), 'topology');
			assert.strictEqual(fp.getPlanId(), 'studio');
			assert.strictEqual(fp.hasPendingPersist(), false, 'rollback must not leave failed import values queued');
			await flushMicrotasks();
			allKeys.forEach(k => assert.strictEqual(fp.storeGet(k), before[k]));
		}

		// Failure after CUSTOM_KEY was removed by a custom-less import restores CUSTOM_KEY too.
		{
			const { fp } = loadFloorplan();
			fp.setPersistHandler(() => ({ ok: true }));
			fp.storeSet(KEYS.CUSTOM, JSON.stringify({ dataUrl: 'data:image/png;base64,QUJD', name: 'keep', aspect: 0.7 }));
			fp.storeSet(KEYS.FLOORS, JSON.stringify({ active: 0, items: [{ idNum: 3, name: '3F', planId: 'onebed', heightM: 3, slab: 'wood' }] }));
			await flushMicrotasks();
			const beforeCustom = fp.storeGet(KEYS.CUSTOM);
			const beforeFloors = fp.storeGet(KEYS.FLOORS);
			fp.__wrapStoreSet(orig => function(k, v) {
				if (k === KEYS.POS) return false;
				return orig(k, v);
			});
			assert.throws(() => fp.importState(validImport({
				custom: null,
				floors: { active: 0, items: [{ idNum: 4, name: '4F', planId: 'twobed', heightM: 3, slab: 'concrete' }] }
			})), /storage is full/);
			assert.strictEqual(fp.storeGet(KEYS.CUSTOM), beforeCustom);
			assert.strictEqual(fp.storeGet(KEYS.FLOORS), beforeFloors);
		}
	});

	// 3. flushPersist failure handling: retries, newer-value protection, no delete resurrection, budget cap.
	await test('flushPersist retries failed batches after 2s and never loses or clobbers PENDING_SET', async () => {
		const ft = makeFakeTimers();
		ft.install();
		try {
			// 3a. First reject, then resolve {ok:false}, then succeed (no new writes in between).
			{
				const { fp } = loadFloorplan();
				const patches = [];
				let calls = 0;
				fp.setPersistHandler(patch => {
					calls++;
					patches.push(patch);
					if (calls === 1) return Promise.reject(new Error('network down /tmp/private'));
					if (calls === 2) return Promise.resolve({ ok: false, error: 'too big' });
					return Promise.resolve({ ok: true });
				});
				fp.storeSet('zmesh.fp.plan.v1', 'onebed');
				await flushMicrotasks();
				assert.strictEqual(calls, 1, 'first microtask flush must run immediately');
				assert.strictEqual(fp.hasPendingPersist(), true);
				assert.strictEqual(ft.count(), 1, 'one backoff timer scheduled after failure');

				ft.runAll(); // 2s retry 1 -> resolves {ok:false}
				await flushMicrotasks();
				assert.strictEqual(calls, 2);
				assert.strictEqual(fp.hasPendingPersist(), true);
				assert.strictEqual(ft.count(), 1, 'second backoff timer scheduled');

				ft.runAll(); // 2s retry 2 -> succeeds
				await flushMicrotasks();
				assert.strictEqual(calls, 3);
				assert.deepStrictEqual(patches[2].set, { 'zmesh.fp.plan.v1': 'onebed' });
				assert.strictEqual(fp.hasPendingPersist(), false);
				assert.strictEqual(ft.count(), 0, 'no residual timers after success');
			}

			// 3b. Newer write during flight is kept; delete during flight is not resurrected.
			{
				const { fp } = loadFloorplan();
				let rejectBatch = null;
				let resolveBatch = null;
				const seen = [];
				fp.setPersistHandler(patch => {
					seen.push(JSON.parse(JSON.stringify(patch)));
					return new Promise((res, rej) => { resolveBatch = res; rejectBatch = rej; });
				});
				fp.storeSet('zmesh.fp.plan.v1', 'studio');
				fp.storeSet('zmesh.fp.pos.v2', 'first');
				await flushMicrotasks();
				assert.strictEqual(seen.length, 1);
				// While batch 1 is in flight, user writes a newer value to plan and deletes pos.
				fp.storeSet('zmesh.fp.plan.v1', 'fourbed');
				fp.storeRemove('zmesh.fp.pos.v2');
				rejectBatch(new Error('offline'));
				await flushMicrotasks();
				// Failed old values merged back, but must not overwrite 'fourbed' or resurrect pos.
				ft.runAll();
				await flushMicrotasks();
				assert.strictEqual(seen.length, 2, 'retry after user edits must send updated batch');
				assert.strictEqual(seen[1].set['zmesh.fp.plan.v1'], 'fourbed');
				assert(!('zmesh.fp.pos.v2' in seen[1].set), 'deleted key must not be resurrected into PENDING_SET');
				assert(seen[1].remove.includes('zmesh.fp.pos.v2'), 'delete must still be sent');
				resolveBatch({ ok: true });
				await flushMicrotasks();
				assert.strictEqual(fp.hasPendingPersist(), false);
			}

			// 3c. Exhausting 3 retries keeps entries in pending without timers; next storeSet flushes them.
			{
				const { fp } = loadFloorplan();
				let calls = 0;
				let succeed = false;
				fp.setPersistHandler(() => {
					calls++;
					return Promise.resolve(succeed ? { ok: true } : { ok: false });
				});
				fp.storeSet('zmesh.fp.edit.v1', '{"keep":1}');
				await flushMicrotasks();
				assert.strictEqual(calls, 1);
				for (let r = 0; r < 3; r++) {
					assert.strictEqual(ft.count(), 1, 'retry timer scheduled for attempt ' + (r + 1));
					ft.runAll();
					await flushMicrotasks();
				}
				assert.strictEqual(calls, 4, '1 initial attempt + at most 3 automatic retries');
				assert.strictEqual(ft.count(), 0, 'no infinite retry timers after budget exhausted');
				assert.strictEqual(fp.hasPendingPersist(), true, 'data stays queued after retries exhausted');
				assert.strictEqual(fp.storeGet('zmesh.fp.edit.v1'), '{"keep":1}');

				succeed = true;
				fp.storeSet('zmesh.fp.plan.v1', 'twobed'); // next user write triggers flush
				await flushMicrotasks();
				assert.strictEqual(calls, 5);
				assert.strictEqual(fp.hasPendingPersist(), false);
				assert.strictEqual(ft.count(), 0);
			}
		} finally {
			ft.restore();
		}
	});

	// 4. DSATUR tone assignment: zero wall-neighbour tone conflicts for 6+1 and 8+1 corridors.
	await test('assignRoomTones gives zero wall-sharing conflicts for 6+1 and 8+1 corridors', async () => {
		const { fp } = loadFloorplan();
		function assertNoConflict(rooms) {
			const tones1 = fp.assignRoomTones(rooms);
			const tones2 = fp.assignRoomTones(rooms);
			assert.deepStrictEqual(tones1, tones2, 'tone assignment must be deterministic');
			assert.strictEqual(tones1.length, rooms.length);
			let pairs = 0;
			for (let i = 0; i < rooms.length; i++) {
				assert(Number.isInteger(tones1[i]) && tones1[i] >= 0 && tones1[i] < 8);
				for (let j = i + 1; j < rooms.length; j++) {
					if (fp.roomsShareWall(rooms[i], rooms[j])) {
						pairs++;
						assert.notStrictEqual(tones1[i], tones1[j], 'rooms ' + i + ' and ' + j + ' share wall with tone ' + tones1[i]);
					}
				}
			}
			return pairs;
		}

		const kinds = ['living', 'living', 'bed', 'study'];
		const bkinds = ['balcony', 'balcony', 'entry', 'bath'];
		const r8 = [];
		for (let i = 0; i < 4; i++) r8.push({ x: i * 100, y: 0, w: 100, h: 180, kind: kinds[i] });
		for (let i = 0; i < 4; i++) r8.push({ x: i * 100, y: 220, w: 100, h: 180, kind: bkinds[i] });
		const cor8 = { x: 0, y: 180, w: 400, h: 40, kind: 'entry' };
		const r8last = r8.concat([cor8]);
		assert(pairsCount(fp, r8last) >= 8);
		assertNoConflict(r8last);
		assertNoConflict([cor8].concat(r8));
		assertNoConflict(r8.slice(0, 4).concat([cor8], r8.slice(4)));

		// 6 rooms + 1 corridor (3 above + 3 below a 300x40 corridor)
		const r6 = [];
		for (let i = 0; i < 3; i++) r6.push({ x: i * 100, y: 0, w: 100, h: 180, kind: ['living', 'bed', 'study'][i] });
		for (let i = 0; i < 3; i++) r6.push({ x: i * 100, y: 220, w: 100, h: 180, kind: ['bath', 'kitchen', 'balcony'][i] });
		const cor6 = { x: 0, y: 180, w: 300, h: 40, kind: 'entry' };
		assertNoConflict(r6.concat([cor6]));
		assertNoConflict([cor6].concat(r6));

		// KIND_TONE preference still honoured when free, point contact is not a shared wall.
		assert.strictEqual(fp.assignRoomTones([{ x: 0, y: 0, w: 100, h: 100, kind: 'living' }])[0], 0);
		assert.strictEqual(fp.roomsShareWall({ x: 0, y: 0, w: 100, h: 100 }, { x: 100, y: 100, w: 100, h: 100 }), false);
	});
	function pairsCount(fp, rooms) {
		let n = 0;
		for (let i = 0; i < rooms.length; i++)
			for (let j = i + 1; j < rooms.length; j++)
				if (fp.roomsShareWall(rooms[i], rooms[j])) n++;
		return n;
	}

	// 5. Cancelled editor drag 4 combinations + blur never move saved room; pointerup never rolls back.
	await test('editor room drag cancellation restores (0.49,0.49) and normal pointerup is not rolled back', async () => {
		function runCase(cancelType, beforeRaf) {
			const { fp, win, flushRaf } = loadFloorplan();
			fp.setPersistHandler(() => ({ ok: true }));
			const planId = 'twobed';
			let draft = [
				{ id: 'r1', name: 'R1', kind: 'living', mw: 3, mh: 3, mx: 0.49, my: 0.49, explicit: true },
				{ id: 'r2', name: 'R2', kind: 'bed', mw: 3, mh: 3, mx: 6, my: 5, explicit: true }
			];
			const stage = new El('div');
			const svg = fp.buildEditorPreviewSvg(draft, planId, { skipResolve: true });
			stage.appendChild(svg);
			let dragState = null;
			const ends = [];
			// Mirrors overview.js openFloorplanEditor handlers verbatim.
			fp.attachEditorRoomDrag(svg, {
				onStart(rid) {
					const rm = draft.find(r => r.id === rid);
					if (!rm) return;
					dragState = { active: true, rid: rid, tr: fp.editableLayoutTransformForRooms(draft, planId), startMx: rm.mx, startMy: rm.my, moved: false };
				},
				onMove(rid, dxSvg, dySvg) {
					if (!dragState || dragState.rid !== rid) return;
					dragState.moved = true;
					const scale = Math.max(1, dragState.tr.scale);
					const nmx = Math.round((dragState.startMx + dxSvg / scale) * 100) / 100;
					const nmy = Math.round((dragState.startMy + dySvg / scale) * 100) / 100;
					draft = draft.map(r => r.id !== rid ? r : Object.assign({}, r, { mx: nmx, my: nmy }));
				},
				onEnd(rid) {
					ends.push(rid);
					if (dragState && dragState.moved)
						draft = fp.resolveDraftRooms(draft, rid);
					dragState = null;
				}
			});
			const hit = svg.querySelectorAll('.zmesh-fp-editor-hit').find(h => h.getAttribute('data-editor-room-id') === 'r1');
			hit.fire('pointerdown', { clientX: 100, clientY: 100, button: 0, pointerId: 7 });
			win.dispatchEvent(Object.assign(new Event('pointermove', { cancelable: true }), { clientX: 180, clientY: 140, pointerId: 7 }));
			if (!beforeRaf) flushRaf();
			if (cancelType === 'lostpointercapture') {
				stage.fire('lostpointercapture', { pointerId: 7 });
			} else if (cancelType === 'blur') {
				win.dispatchEvent(new Event('blur'));
			} else {
				win.dispatchEvent(Object.assign(new Event(cancelType, { cancelable: true }), { pointerId: 7 }));
			}
			// Save action (same API overview.js save() calls).
			fp.saveEditableRooms(planId, draft);
			const persisted = fp.getEditableRooms(planId).find(r => r.id === 'r1');
			return { mx: persisted.mx, my: persisted.my, ends: ends, svg, stage, win, fp, draft };
		}

		for (const ct of ['pointercancel', 'lostpointercapture']) {
			for (const beforeRaf of [true, false]) {
				const r = runCase(ct, beforeRaf);
				assert.deepStrictEqual([r.mx, r.my], [0.49, 0.49], ct + ' beforeRaf=' + beforeRaf + ' must not move saved room');
				assert.deepStrictEqual(r.ends, ['r1']);
			}
		}
		{
			const b = runCase('blur', false);
			assert.deepStrictEqual([b.mx, b.my], [0.49, 0.49]);
			const b2 = runCase('blur', true);
			assert.deepStrictEqual([b2.mx, b2.my], [0.49, 0.49]);
		}
		// Normal pointerup before/after rAF + browser-emitted lostpointercapture afterwards.
		for (const beforeRaf of [true, false]) {
			const { fp, win, flushRaf } = loadFloorplan();
			fp.setPersistHandler(() => ({ ok: true }));
			const planId = 'twobed';
			let draft = [
				{ id: 'r1', name: 'R1', kind: 'living', mw: 3, mh: 3, mx: 0.49, my: 0.49, explicit: true }
			];
			const stage = new El('div');
			const svg = fp.buildEditorPreviewSvg(draft, planId, { skipResolve: true });
			stage.appendChild(svg);
			let dragState = null;
			fp.attachEditorRoomDrag(svg, {
				onStart(rid) {
					const rm = draft.find(r => r.id === rid);
					dragState = { active: true, rid: rid, tr: fp.editableLayoutTransformForRooms(draft, planId), startMx: rm.mx, startMy: rm.my, moved: false };
				},
				onMove(rid, dxSvg, dySvg) {
					if (!dragState) return;
					dragState.moved = true;
					const scale = Math.max(1, dragState.tr.scale);
					draft = draft.map(r => r.id === rid ? Object.assign({}, r, {
						mx: Math.round((dragState.startMx + dxSvg / scale) * 100) / 100,
						my: Math.round((dragState.startMy + dySvg / scale) * 100) / 100
					}) : r);
				},
				onEnd(rid) {
					if (dragState && dragState.moved) draft = fp.resolveDraftRooms(draft, rid);
					dragState = null;
				}
			});
			const hit = svg.querySelectorAll('.zmesh-fp-editor-hit')[0];
			hit.fire('pointerdown', { clientX: 100, clientY: 100, button: 0, pointerId: 3 });
			win.dispatchEvent(Object.assign(new Event('pointermove', { cancelable: true }), { clientX: 180, clientY: 140, pointerId: 3 }));
			if (!beforeRaf) flushRaf();
			win.dispatchEvent(Object.assign(new Event('pointerup', { cancelable: true }), { clientX: 180, clientY: 140, pointerId: 3 }));
			// Simulate browser follow-up capture-loss event after pointerup.
			stage.fire('lostpointercapture', { pointerId: 3 });
			win.dispatchEvent(Object.assign(new Event('lostpointercapture'), { pointerId: 3 }));
			fp.saveEditableRooms(planId, draft);
			const saved = fp.getEditableRooms(planId).find(r => r.id === 'r1');
			assert.notDeepStrictEqual([saved.mx, saved.my], [0.49, 0.49], 'pointerup position must be committed');
		}
	});

	// 6. Background image compression target (620 KB, q=0.78, dim*0.78 min 800, 6 rounds, one canvas) and pixel guard.
	await test('image pixel limits and header parsing guard against decompression bombs', async () => {
		const { fp } = loadFloorplan();
		assert.strictEqual(fp.IMPORT_IMAGE_TARGET_LEN, 620000);
		assert.strictEqual(fp.isImageSizeWithinLimits(8000, 5000), true, '40,000,000 px boundary allowed');
		assert.strictEqual(fp.isImageSizeWithinLimits(8001, 5000), false, '>40,000,000 px rejected');
		assert.strictEqual(fp.isImageSizeWithinLimits(12000, 3333), true);
		assert.strictEqual(fp.isImageSizeWithinLimits(12001, 1000), false, 'width 12001 rejected');
		assert.strictEqual(fp.isImageSizeWithinLimits(1000, 12001), false, 'height 12001 rejected');
		assert.strictEqual(fp.isImageSizeWithinLimits(0, 100), false);

		function pngDataUrl(w, h) {
			const b = Buffer.alloc(24);
			Buffer.from([0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a]).copy(b, 0);
			b.writeUInt32BE(13, 8);
			b.write('IHDR', 12, 'ascii');
			b.writeUInt32BE(w, 16);
			b.writeUInt32BE(h, 20);
			return 'data:image/png;base64,' + b.toString('base64');
		}
		assert.deepStrictEqual(fp.parseImageDimensions(pngDataUrl(6400, 4800)), { width: 6400, height: 4800 });

		// JPEG SOF0 with APP0 segment before SOF.
		const jpg = Buffer.from([
			0xff, 0xd8, 0xff, 0xe0, 0x00, 0x04, 0x00, 0x00,
			0xff, 0xc0, 0x00, 0x11, 0x08, 0x05, 0xdc, 0x07, 0x80, 0x03, 0x11, 0x00, 0xff, 0xd9
		]);
		// height 0x05dc = 1500, width 0x0780 = 1920
		assert.deepStrictEqual(fp.parseImageDimensions('data:image/jpeg;base64,' + jpg.toString('base64')), { width: 1920, height: 1500 });

		// WebP VP8X dimensions (minus-one 24-bit little endian).
		const webp = Buffer.alloc(30);
		webp.write('RIFF', 0, 'ascii'); webp.write('WEBP', 8, 'ascii'); webp.write('VP8X', 12, 'ascii');
		webp.writeUInt32LE(10, 16);
		webp[24] = (1600 - 1) & 0xff; webp[25] = ((1600 - 1) >> 8) & 0xff;
		webp[27] = (1200 - 1) & 0xff; webp[28] = ((1200 - 1) >> 8) & 0xff;
		assert.deepStrictEqual(fp.parseImageDimensions('data:image/webp;base64,' + webp.toString('base64')), { width: 1600, height: 1200 });

		// importState rejects a pixel-bomb custom image up front without touching stored keys.
		const prevCustom = fp.storeGet(KEYS.CUSTOM);
		assert.throws(() => fp.importState(validImport({
			planId: 'custom',
			custom: { dataUrl: pngDataUrl(12001, 100), name: 'bomb', aspect: 0.5 }
		})), /12000|像素/);
		assert.strictEqual(fp.storeGet(KEYS.CUSTOM), prevCustom);

		// importImageFile must reject bomb headers BEFORE instantiating Image (no decode).
		let imageConstructed = 0;
		const prevImage = global.Image, prevFR = global.FileReader;
		global.Image = function() {
			imageConstructed++;
			this.src = '';
		};
		global.FileReader = function() {
			this.readAsDataURL = () => {
				const self = this;
				Promise.resolve().then(() => self.onload && self.onload());
			};
		};
		try {
			const { fp: fp2 } = loadFloorplan();
			// Subclass-like closure to inject the bomb dataUrl into FileReader result.
			global.FileReader = function() {
				this.readAsDataURL = () => {
					this.result = pngDataUrl(13000, 2000);
					const self = this;
					Promise.resolve().then(() => self.onload && self.onload());
				};
			};
			await assert.rejects(
				fp2.importImageFile({ type: 'image/png', size: 1024, name: 'bomb.png' }),
				/12000|像素/
			);
			assert.strictEqual(imageConstructed, 0, 'bomb must be rejected before Image decode');
		} finally {
			global.Image = prevImage;
			global.FileReader = prevFR;
		}
	});

	await test('importImageFile compresses with one canvas, 0.78 initial quality, min 800px and 620000 target', async () => {
		const prevImage = global.Image, prevFR = global.FileReader;
		try {
			// Case A: converges on 3rd attempt.
			{
				const sizes = [700000, 650000, 615000];
				const calls = [];
				let canvasCount = 0;
				const fakeDoc = {
					createElementNS: (ns, tag) => new El(tag),
					createTextNode: t => ({ text: String(t) }),
					createElement(tag) {
						if (tag !== 'canvas') return new El(tag);
						canvasCount++;
						return {
							width: 0, height: 0,
							getContext() {
								return { fillStyle: '', fillRect() {}, drawImage() {} };
							},
							toDataURL(type, q) {
								calls.push({ cw: this.width, ch: this.height, q: q });
								const len = sizes[Math.min(calls.length - 1, sizes.length - 1)];
								return 'data:image/jpeg;base64,' + 'A'.repeat(Math.max(0, len - 23));
							}
						};
					}
				};
				global.Image = function() {
					this.naturalWidth = 2000;
					this.naturalHeight = 1000;
					Object.defineProperty(this, 'src', { set: v => { Promise.resolve().then(() => this.onload && this.onload()); } });
				};
				global.FileReader = function() {
					this.readAsDataURL = () => {
						this.result = 'data:image/png;base64,AAAA';
						const self = this;
						Promise.resolve().then(() => self.onload && self.onload());
					};
				};
				const { fp } = loadFloorplan({ env: { document: fakeDoc } });
				const out = await fp.importImageFile({ type: 'image/png', size: 50000, name: 'plan.png' });
				assert.strictEqual(canvasCount, 1, 'canvas must be reused');
				assert.strictEqual(calls.length, 3);
				assert.strictEqual(calls[0].q, 0.78);
				assert.deepStrictEqual([calls[0].cw, calls[0].ch], [1600, 800]);
				assert.deepStrictEqual([calls[1].cw, calls[1].ch], [1248, 624]);
				assert(calls[2].q < calls[1].q && calls[1].q < calls[0].q);
				assert(out.dataUrl.length <= 620000);
				assert.strictEqual(out.aspect, 0.5);
			}

			// Case B: never fits within 6 attempts -> exactly 6 encodes, dim floor 800, fixed Chinese error.
			{
				const calls = [];
				let canvasCount = 0;
				const fakeDoc = {
					createElementNS: (ns, tag) => new El(tag),
					createTextNode: t => ({ text: String(t) }),
					createElement(tag) {
						if (tag !== 'canvas') return new El(tag);
						canvasCount++;
						return {
							width: 0, height: 0,
							getContext() { return { fillStyle: '', fillRect() {}, drawImage() {} }; },
							toDataURL(type, q) {
								calls.push({ cw: this.width, ch: this.height, q: q });
								return 'data:image/jpeg;base64,' + 'A'.repeat(700000);
							}
						};
					}
				};
				global.Image = function() {
					this.naturalWidth = 2000;
					this.naturalHeight = 2000;
					Object.defineProperty(this, 'src', { set: v => { Promise.resolve().then(() => this.onload && this.onload()); } });
				};
				const { fp } = loadFloorplan({ env: { document: fakeDoc } });
				let err = null;
				try {
					await fp.importImageFile({ type: 'image/png', size: 50000, name: 'big.png' });
				} catch (e) { err = e; }
				assert(err, 'oversized compressed result must reject');
				assert.strictEqual(err.message, '图片过大，压缩后仍超出大小限制，请选择更小的图片');
				assert.strictEqual(canvasCount, 1);
				assert.strictEqual(calls.length, 6);
				assert.deepStrictEqual(calls.map(c => c.cw), [1600, 1248, 973, 800, 800, 800]);
			}

			// Case C: decoded bitmap exceeds limits despite header pass -> rejected before drawImage and src released.
			{
				let drawCount = 0, releasedSrc = false;
				const fakeDoc = {
					createElementNS: (ns, tag) => new El(tag),
					createTextNode: t => ({ text: String(t) }),
					createElement(tag) {
						return {
							width: 0, height: 0,
							getContext() { return { fillRect() {}, drawImage() { drawCount++; } }; },
							toDataURL() { return 'data:image/jpeg;base64,AAAA'; }
						};
					}
				};
				global.Image = function() {
					this.naturalWidth = 15000;
					this.naturalHeight = 15000;
					Object.defineProperty(this, 'src', {
						set: v => {
							if (v === '') { releasedSrc = true; return; }
							Promise.resolve().then(() => this.onload && this.onload());
						}
					});
				};
				global.FileReader = function() {
					this.readAsDataURL = () => {
						this.result = 'data:image/png;base64,AAAA';
						const self = this;
						Promise.resolve().then(() => self.onload && self.onload());
					};
				};
				const { fp } = loadFloorplan({ env: { document: fakeDoc } });
				await assert.rejects(fp.importImageFile({ type: 'image/png', size: 50000, name: 'huge.png' }), /12000|像素/);
				assert.strictEqual(drawCount, 0, 'drawImage must never run on oversized bitmap');
				assert.strictEqual(releasedSrc, true, 'oversized image src must be released');
			}
		} finally {
			global.Image = prevImage;
			global.FileReader = prevFR;
		}
	});

	console.log('PASS summary (' + passed + ' passed, ' + failed + ' failed)');
	process.exit(failed ? 1 : 0);
})().catch(err => {
	console.error(err);
	process.exit(1);
});
