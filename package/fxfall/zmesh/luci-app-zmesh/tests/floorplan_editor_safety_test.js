// SPDX-License-Identifier: GPL-2.0-only
// Offline regression tests for editor safety features: session undo/redo,
// two-point scale calibration, effective ppm, wallMaterial/calib whitelist
// round-trips and the overview editor toolbar symbols. No RPC / DOM needed.
// Run from luci-app-zmesh: node tests/floorplan_editor_safety_test.js
'use strict';

const assert = require('node:assert').strict;
const fs = require('fs');
const path = require('path');
const { loadModule, loadPo } = require('./load_luci.js');

const FP_PATH = path.join(__dirname, '..', 'htdocs', 'luci-static', 'resources', 'zmesh', 'floorplan.js');
const OVERVIEW_PATH = path.join(__dirname, '..', 'htdocs', 'luci-static', 'resources', 'view', 'zmesh', 'overview.js');
const POT_PATH = path.join(__dirname, '..', 'po', 'templates', 'zmesh.pot');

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

/* Load floorplan.js with a private localStorage + persist sink per instance. */
function loadFloorplan() {
	const localMem = Object.create(null);
	const win = {
		localStorage: {
			getItem: k => (Object.prototype.hasOwnProperty.call(localMem, k) ? localMem[k] : null),
			setItem: (k, v) => { localMem[k] = String(v); },
			removeItem: k => { delete localMem[k]; }
		}
	};
	const fp = loadModule(FP_PATH, { window: win, document: undefined });
	return { fp: fp, localMem: localMem };
}

const KEYS = {
	MODE: 'zmesh.topo.layout.v1',
	PLAN: 'zmesh.fp.plan.v1',
	POS: 'zmesh.fp.pos.v2',
	CUSTOM: 'zmesh.fp.custom.v1',
	EDIT: 'zmesh.fp.edit.v1',
	FLOORS: 'zmesh.fp.floors.v1'
};

function seedRooms(fp, planId, extra) {
	return fp.saveEditableRooms(planId, [
		Object.assign({ id: 'r1', name: 'R1', kind: 'living', mw: 3, mh: 3, mx: 0.5, my: 0.5, explicit: true }, extra),
		{ id: 'r2', name: 'R2', kind: 'bed', mw: 3, mh: 3, mx: 6, my: 5, explicit: true }
	], 'r2', { keepDevicePositions: true });
}

(async () => {
	// 1. Undo/redo round trip: drag + delete, two undos restore geometry, redo restores.
	await test('undo/redo round trip restores drag then delete geometry', async () => {
		const { fp } = loadFloorplan();
		fp.setPersistHandler(() => ({ ok: true }));
		const planId = 'twobed';
		seedRooms(fp, planId);
		const base = fp.getEditableRooms(planId).find(r => r.id === 'r1');
		const baseMx = base.mx, baseMy = base.my;

		// Drag: same persisted path as onRoomMoved in overview.js.
		const moved = fp.translateEditableRoom(planId, 'r1', 40, 20);
		assert.strictEqual(moved.ok, true);
		const afterMove = fp.getEditableRooms(planId).find(r => r.id === 'r1');
		assert.notDeepStrictEqual([afterMove.mx, afterMove.my], [baseMx, baseMy]);
		const movedGeom = [afterMove.mx, afterMove.my];

		// Delete r2.
		const removed = fp.removeEditableRoom(planId, 'r2');
		assert.strictEqual(removed.ok, true);
		assert.strictEqual(fp.getEditableRooms(planId).length, 1);
		assert.strictEqual(fp.planCanUndo(), true);

		// Undo #1: deletion reverted (two rooms, r1 still moved).
		assert.strictEqual(fp.planUndo(), true);
		let rooms = fp.getEditableRooms(planId);
		assert.strictEqual(rooms.length, 2);
		let r1 = rooms.find(r => r.id === 'r1');
		assert.deepStrictEqual([r1.mx, r1.my], movedGeom);
		assert.strictEqual(fp.planCanRedo(), true);

		// Undo #2: drag reverted (r1 back at the pre-drag geometry).
		assert.strictEqual(fp.planUndo(), true);
		rooms = fp.getEditableRooms(planId);
		assert.strictEqual(rooms.length, 2);
		r1 = rooms.find(r => r.id === 'r1');
		assert.deepStrictEqual([r1.mx, r1.my], [baseMx, baseMy]);

		// Redo #1: drag applied again; Redo #2: deletion applied again.
		assert.strictEqual(fp.planRedo(), true);
		rooms = fp.getEditableRooms(planId);
		r1 = rooms.find(r => r.id === 'r1');
		assert.deepStrictEqual([r1.mx, r1.my], movedGeom);
		assert.strictEqual(rooms.length, 2);
		assert.strictEqual(fp.planRedo(), true);
		assert.strictEqual(fp.getEditableRooms(planId).length, 1);
		assert.strictEqual(fp.planCanRedo(), false);
		assert.strictEqual(fp.planUndo(), true);
	});

	// 2. Undo stack is capped at 25 entries; redo clears on a new change.
	await test('undo stack caps at 25 and a new change clears the redo stack', async () => {
		const { fp } = loadFloorplan();
		fp.setPersistHandler(() => ({ ok: true }));
		const planId = 'twobed';
		seedRooms(fp, planId);
		// 30 explicit persisted changes -> only the last 25 snapshots survive.
		for (let i = 0; i < 30; i++) {
			const rooms = fp.getEditableRooms(planId).map(r => Object.assign({}, r));
			rooms[0].mw = 3 + (i % 2);
			fp.saveEditableRooms(planId, rooms, rooms[0].id, { keepDevicePositions: true });
		}
		let undos = 0;
		while (fp.planCanUndo() && undos < 40) {
			assert.strictEqual(fp.planUndo(), true);
			undos++;
		}
		assert.strictEqual(undos, 25, 'undo stack must cap at 25 snapshots');
		// Redo every step, then a fresh change clears the redo stack.
		while (fp.planCanRedo())
			assert.strictEqual(fp.planRedo(), true);
		const rooms = fp.getEditableRooms(planId).map(r => Object.assign({}, r));
		rooms[0].name = 'Renamed';
		fp.saveEditableRooms(planId, rooms, rooms[0].id, { keepDevicePositions: true });
		assert.strictEqual(fp.planCanRedo(), false, 'new change must clear the redo stack');
		assert.strictEqual(fp.planCanUndo(), true);
	});

	// 3. Two-point calibration math + area/ppm consumption via getEffectivePpm.
	await test('calibration math: 120 px / 4 m -> ppm 30 and areas follow getEffectivePpm', async () => {
		const { fp } = loadFloorplan();
		const planId = 'twobed';
		const tpl = fp.getTemplate(planId);
		const outerArea = (tpl.outer || []).reduce((s, o) => s + o.w * o.h, 0);
		const tplPpm = Math.sqrt(outerArea / Math.max(1, tpl.area));
		assert.ok(Math.abs(fp.getEffectivePpm(tpl) - tplPpm) < 1e-9, 'effective ppm falls back to templatePpm');

		const roomsBefore = fp.getEditableRooms(planId);
		const res = fp.setPlanCalibration(planId, { x: 0, y: 0 }, { x: 120, y: 0 }, 4);
		assert.ok(res && Math.abs(res.ppm - 30) < 1e-9, '120 px / 4 m must yield ppm 30');
		assert.strictEqual(fp.getPlanCalib(planId).ppm, 30);
		assert.strictEqual(fp.getEffectivePpm(tpl), 30);
		assert.ok(Math.abs(fp.getEffectivePpm({ id: planId }) - 30) < 1e-9);

		// Template-derived metre dimensions and label areas follow the new ppm.
		const roomsAfter = fp.getEditableRooms(planId);
		assert.ok(Math.abs(roomsAfter[0].mw - tpl.rooms[0].w / 30) < 0.011,
			'room metres must use the calibrated ppm');
		assert.ok(Math.abs(roomsAfter[0].mw * roomsAfter[0].mh -
			roomsBefore[0].mw * roomsBefore[0].mh) > 0.01,
			'area must change with the effective ppm');

		// Invalid inputs are rejected without changing state.
		assert.strictEqual(fp.setPlanCalibration(planId, { x: 0, y: 0 }, { x: 0, y: 0 }, 4), null);
		assert.strictEqual(fp.setPlanCalibration(planId, { x: 0, y: 0 }, { x: 120, y: 0 }, 0), null);
		assert.strictEqual(fp.setPlanCalibration(planId, { x: 0, y: 0 }, { x: 120, y: 0 }, -1), null);
		assert.strictEqual(fp.getPlanCalib(planId).ppm, 30);

		// Clearing calibration restores the template fallback.
		assert.strictEqual(fp.clearPlanCalibration(planId), true);
		assert.strictEqual(fp.getPlanCalib(planId), null);
		assert.ok(Math.abs(fp.getEffectivePpm(tpl) - tplPpm) < 1e-9);
	});

	// 4. calib and wallMaterial survive saves, restores and export/import round-trips.
	await test('calib and wallMaterial survive saves, restore-default and import/export', async () => {
		const { fp } = loadFloorplan();
		fp.setPersistHandler(() => ({ ok: true }));
		const planId = 'twobed';
		const res = fp.setPlanCalibration(planId, { x: 0, y: 0 }, { x: 200, y: 0 }, 10);
		assert.strictEqual(res.ppm, 20);
		seedRooms(fp, planId, { wallMaterial: 'brick' });
		const saved = fp.getEditableRooms(planId).find(r => r.id === 'r1');
		assert.strictEqual(saved.wallMaterial, 'brick', 'wallMaterial must survive saveEditableRooms');
		assert.strictEqual(fp.getPlanCalib(planId).ppm, 20, 'calib must survive saveEditableRooms');

		assert.strictEqual(fp.normalizeRoom({ id: 'r9', name: 'X', mw: 2, mh: 2, mx: 0, my: 0,
			wallMaterial: 'lowe', explicit: true }, 0).wallMaterial, 'lowe');
		assert.strictEqual(fp.normalizeRoom({ id: 'r9', name: 'X', mw: 2, mh: 2, mx: 0, my: 0,
			wallMaterial: 'kryptonite', explicit: true }, 0).wallMaterial, undefined);

		// Export keeps the whitelisted calib and material; import restores both.
		const exp = fp.exportState();
		assert.strictEqual(exp.edits[planId].calib.ppm, 20);
		assert.strictEqual(exp.edits[planId].rooms[0].wallMaterial, 'brick');
		const { fp: fp2 } = loadFloorplan();
		fp2.setPersistHandler(() => ({ ok: true }));
		fp2.importState(JSON.parse(JSON.stringify(exp)));
		assert.strictEqual(fp2.getPlanCalib(planId).ppm, 20);
		assert.strictEqual(fp2.getEditableRooms(planId).find(r => r.id === 'r1').wallMaterial, 'brick');

		// Calib-only entries (no rooms) survive export/import too.
		fp2.removeEditableRoom(planId, 'r1');
		fp2.removeEditableRoom(planId, 'r2');
		const { fp: fp3 } = loadFloorplan();
		fp3.setPersistHandler(() => ({ ok: true }));
		fp3.importState(JSON.parse(JSON.stringify(fp2.exportState())));
		assert.strictEqual(fp3.getPlanCalib(planId).ppm, 20);

		// Restore-default keeps the calibration by default.
		fp3.resetPlanEdits(planId);
		assert.strictEqual(fp3.getPlanCalib(planId).ppm, 20);
		// ...and is dropped when the plan itself is replaced.
		fp3.resetPlanEdits(planId, false);
		assert.strictEqual(fp3.getPlanCalib(planId), null);
	});

	// 5. svgPlanPoint converts screen coordinates via the CTM inverse.
	await test('svgPlanPoint inverts the screen CTM (2x scale + offset)', async () => {
		const { fp } = loadFloorplan();
		const fakeSvg = {
			getScreenCTM() { return { a: 2, b: 0, c: 0, d: 2, e: 10, f: 20 }; }
		};
		assert.deepStrictEqual(fp.svgPlanPoint(fakeSvg, { clientX: 12, clientY: 24 }), { x: 1, y: 2 });
		assert.deepStrictEqual(fp.svgPlanPoint(fakeSvg, { clientX: 30, clientY: 40 }), { x: 10, y: 10 });
		// Rotation+scale matrix: a=0,d=0,b=1,c=-1 (90 degree rotation).
		const rot = { getScreenCTM() { return { a: 0, b: 1, c: -1, d: 0, e: 0, f: 0 }; } };
		assert.deepStrictEqual(fp.svgPlanPoint(rot, { clientX: 5, clientY: 7 }), { x: 7, y: -5 });
		// Degenerate CTM falls back to raw client coordinates instead of NaN.
		const bad = { getScreenCTM() { return { a: 0, b: 0, c: 0, d: 0, e: 0, f: 0 }; } };
		assert.deepStrictEqual(fp.svgPlanPoint(bad, { clientX: 3, clientY: 4 }), { x: 3, y: 4 });
		assert.strictEqual(fp.svgPlanPoint(null, { clientX: 1, clientY: 1 }), null);
		assert.strictEqual(fp.svgPlanPoint(fakeSvg, null), null);
	});

	// 6. overview.js editor toolbar symbols exist; the forbidden-symbol list is empty.
	await test('overview.js exposes undo/redo/calibration symbols and no forbidden listeners', async () => {
		const src = fs.readFileSync(OVERVIEW_PATH, 'utf8');
		[
			'zmesh-fp-undo-btn', 'zmesh-fp-redo-btn', 'zmesh-fp-calib-btn',
			'planCanUndo', 'planCanRedo', 'planUndo', 'planRedo',
			'svgPlanPoint', 'setPlanCalibration', 'getPlanCalib', 'clearPlanCalibration',
			'zmesh-fp-r-mat', 'listWallMaterials', 'zmesh-fp-calibrating'
		].forEach(sym => assert.ok(src.indexOf(sym) >= 0, 'overview.js must reference ' + sym));
		const forbidden = [
			'attachOrbitCamera',
			"document.addEventListener('keydown'",
			"addEventListener('wheel'",
			"addEventListener('contextmenu'",
			'clientToSvgPoint'
		];
		forbidden.forEach(sym => assert.ok(src.indexOf(sym) < 0, 'forbidden symbol present: ' + sym));
		assert.ok(!/addEventListener\(\s*'(wheel|contextmenu|pointerdown|pointermove|pointerup|pointercancel)'/.test(src),
			'overview.js must not add wheel/pointer/contextmenu listeners');
		assert.ok(!/document\.addEventListener\(\s*'(keydown|wheel|contextmenu|pointermove)'/.test(src),
			'overview.js must not add global key/wheel/pointer listeners');
		// Calibration interacts with the preview via click only.
		assert.ok(/addEventListener\('click', onCalibClick\)/.test(src));
	});

	// 7. Undo never persists stack state; snapshots stay session-level and storage-neutral.
	await test('undo restore keeps storage keys consistent and never writes new localStorage keys', async () => {
		const { fp, localMem } = loadFloorplan();
		fp.setPersistHandler(() => ({ ok: true }));
		const planId = 'twobed';
		seedRooms(fp, planId);
		const keysBefore = Object.keys(localMem).sort();
		fp.removeEditableRoom(planId, 'r2');
		assert.strictEqual(fp.planUndo(), true);
		const keysAfter = Object.keys(localMem).sort();
		assert.deepStrictEqual(keysAfter, keysBefore, 'undo must not introduce new storage keys');
		assert.strictEqual(fp.getEditableRooms(planId).length, 2);
	});

	// 8. Translation catalogues (po + pot) contain the new editor-safety msgids.
	await test('PO/POT catalogues contain the new editor safety msgids', async () => {
		const po = loadPo('zh_Hans');
		const potSrc = fs.readFileSync(POT_PATH, 'utf8');
		const required = [
			'Undo', 'Redo', 'Calibrate scale',
			'Enter the real length between the two points (meters)',
			'Calibration saved', 'Clear calibration',
			'Wall material', 'Not set',
			'Calibration cleared', 'Start calibration', 'Stop calibration',
			'Invalid calibration length.',
			'Click two points on the plan to measure a known distance.'
		];
		required.forEach(id => {
			assert.ok(Object.prototype.hasOwnProperty.call(po, id), 'zh_Hans po missing msgid: ' + id);
			assert.ok(po[id].length > 0, 'zh_Hans po has empty translation for: ' + id);
			assert.ok(potSrc.indexOf('msgid "' + id + '"') >= 0, 'pot missing msgid: ' + id);
		});
		// Material option labels reuse existing attenuation reference msgids.
		[ 'Glass window (4-6 mm)', 'Timber door / gypsum board', 'Brick / block masonry wall',
		  'Low-E double glazing', 'Reinforced concrete shear wall', 'Steel security door' ]
			.forEach(id => assert.ok(po[id] && po[id].length > 0, 'material label missing: ' + id));
	});

	console.log('Editor safety suite: ' + passed + ' passed, ' + failed + ' failed');
	process.exit(failed ? 1 : 0);
})().catch(err => {
	console.error(err);
	process.exit(1);
});
