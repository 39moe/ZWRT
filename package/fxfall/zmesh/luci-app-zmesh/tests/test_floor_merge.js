// SPDX-License-Identifier: GPL-2.0-only
'use strict';
/*
 * Multi-floor merge view + middle-floor single-router cross-floor coverage tests.
 * CommonJS, Node 18/21 compatible, zero external dependencies.
 *
 * Covers:
 *  - getFloorMerge / setFloorMerge sanitisation and localStorage failure fallback
 *  - slabLossBetween adjacent / multi-slab accumulation
 *  - buildFloorMergePanelData for "3 floors, router only on 2F" (cross_floor_slab
 *    sources, slab_loss_db and dz_m, local RSSI stronger than cross-floor RSSI)
 *  - renderFloorMergePanelSvg DOM safety, idempotent markers/labels, 2D/3D and
 *    coverage on/off switching without layer accumulation
 */
const assert = require('assert');
const fs = require('fs');
const path = require('path');

const ROOT = path.join(__dirname, '..');
const RES = path.join(ROOT, 'htdocs', 'luci-static', 'resources');
const FP_SRC = fs.readFileSync(path.join(RES, 'zmesh', 'floorplan.js'), 'utf8');
const OV_SRC = fs.readFileSync(path.join(RES, 'view', 'zmesh', 'overview.js'), 'utf8');
const SIG_SRC = fs.readFileSync(path.join(RES, 'zmesh', 'signal_ie.js'), 'utf8');
const COV_SRC = fs.readFileSync(path.join(RES, 'zmesh', 'coverage.js'), 'utf8');

if (!String.prototype.format) {
	String.prototype.format = function() {
		const a = arguments;
		let i = 0;
		return String(this).replace(/%[sd]/g, () => (i < a.length ? String(a[i++]) : ''));
	};
}

function loadPlain(src, names, map) {
	return new Function(...names.map(n => n), src)(...names.map(n => map[n]));
}

/* Extract top-level function declarations verbatim so pure helpers stay private
 * in production code while still being directly unit-tested. */
function extractFunctions(src, fnNames) {
	function skipString(s, i) {
		const q = s[i];
		i++;
		while (i < s.length) {
			if (s[i] === '\\') i += 2;
			else if (s[i] === q) return i + 1;
			else i++;
		}
		return i;
	}
	let out = '';
	for (const name of fnNames) {
		const start = src.indexOf('function ' + name + '(');
		assert.ok(start >= 0, 'function ' + name + ' found in overview.js');
		const braceStart = src.indexOf('{', start);
		let depth = 0, i = braceStart;
		for (; i < src.length; i++) {
			const ch = src[i];
			if (ch === "'" || ch === '"' || ch === '`') { i = skipString(src, i) - 1; continue; }
			if (ch === '/' && src[i + 1] === '/') { while (i < src.length && src[i] !== '\n') i++; continue; }
			if (ch === '/' && src[i + 1] === '*') { i = src.indexOf('*/', i + 2) + 1; continue; }
			if (ch === '{') depth++;
			else if (ch === '}') { depth--; if (depth === 0) break; }
		}
		out += src.slice(start, i + 1) + '\n';
	}
	return out;
}

/* Minimal but DOM-compliant SVG element stub: insertBefore throws NotFoundError
 * when refNode is not a child (catches cross-parent insertBefore bugs), and
 * appendChild moves nodes that already have a parent. */
function matchesSimple(el, sel) {
	if (!el || el.nodeType === 3) return false;
	sel = sel.trim();
	let pos = 0;
	const tagMatch = sel.match(/^[a-zA-Z][\w-]*|^\*/);
	if (tagMatch) {
		if (tagMatch[0] !== '*' && el.tagName !== tagMatch[0]) return false;
		pos = tagMatch[0].length;
	}
	const rest = sel.slice(pos);
	const re = /\.([\w-]+)|\[([\w-]+)(?:="([^"]*)")?\]/g;
	let m, last = 0;
	while ((m = re.exec(rest))) {
		if (m.index !== last) return false;
		last = re.lastIndex;
		if (m[1]) {
			const cls = String(el.getAttribute('class') || '').split(/\s+/);
			if (!cls.includes(m[1])) return false;
		} else if (m[3] === undefined) {
			if (el.getAttribute(m[2]) === null) return false;
		} else if (el.getAttribute(m[2]) !== m[3]) {
			return false;
		}
	}
	return last === rest.length;
}

class SvgEl {
	constructor(tag, doc) {
		this.tagName = tag;
		this.nodeType = 1;
		this.ownerDocument = doc;
		this.attrs = {};
		this.childNodes = [];
		this.parentNode = null;
		this.style = {};
		const self = this;
		this.classList = {
			_list() { return String(self.attrs['class'] || '').split(/\s+/).filter(Boolean); },
			add(...cs) { const l = this._list(); cs.forEach(c => { if (!l.includes(c)) l.push(c); }); self.attrs['class'] = l.join(' '); },
			remove(...cs) { self.attrs['class'] = this._list().filter(c => !cs.includes(c)).join(' '); },
			contains(c) { return this._list().includes(c); },
			toggle(c, force) {
				const has = this.contains(c);
				const on = force === undefined ? !has : !!force;
				if (on && !has) this.add(c); else if (!on && has) this.remove(c);
				return on;
			}
		};
	}
	get firstChild() { return this.childNodes[0] || null; }
	get parentElement() { return this.parentNode && this.parentNode.nodeType === 1 ? this.parentNode : null; }
	get nextSibling() {
		if (!this.parentNode) return null;
		const a = this.parentNode.childNodes;
		return a[a.indexOf(this) + 1] || null;
	}
	setAttribute(k, v) { this.attrs[k] = String(v); }
	setAttributeNS(ns, k, v) { this.setAttribute(k, v); }
	getAttribute(k) { return Object.prototype.hasOwnProperty.call(this.attrs, k) ? this.attrs[k] : null; }
	removeAttribute(k) { delete this.attrs[k]; }
	appendChild(c) {
		if (c.parentNode) c.parentNode.removeChild(c);
		this.childNodes.push(c);
		c.parentNode = this;
		return c;
	}
	insertBefore(c, ref) {
		if (ref === null || ref === undefined) return this.appendChild(c);
		const idx = this.childNodes.indexOf(ref);
		if (idx < 0) {
			const err = new Error('NotFoundError: insertBefore ref is not a child of this node');
			err.name = 'NotFoundError';
			throw err;
		}
		if (c.parentNode) c.parentNode.removeChild(c);
		this.childNodes.splice(this.childNodes.indexOf(ref), 0, c);
		c.parentNode = this;
		return c;
	}
	removeChild(c) {
		const i = this.childNodes.indexOf(c);
		if (i < 0) throw new Error('NotFoundError: removeChild');
		this.childNodes.splice(i, 1);
		c.parentNode = null;
		return c;
	}
	querySelectorAll(sel) {
		const parts = sel.split(',').map(s => s.trim()).filter(Boolean);
		const out = [];
		function walk(node) {
			for (const ch of node.childNodes) {
				if (ch.nodeType === 1) {
					if (parts.some(p => matchesSimple(ch, p))) out.push(ch);
					walk(ch);
				}
			}
		}
		walk(this);
		return out;
	}
	querySelector(sel) { return this.querySelectorAll(sel)[0] || null; }
}

function makeDoc() {
	return {
		createElementNS: (ns, tag) => new SvgEl(tag, global.__curDoc),
		createElement: (tag) => {
			if (tag === 'canvas') {
				return {
					width: 0, height: 0,
					getContext: () => ({
						createImageData: (w, h) => ({ data: new Uint8ClampedArray(w * h * 4) }),
						putImageData: () => {}
					}),
					toDataURL: () => 'data:image/png;base64,' + 'A'.repeat(80)
				};
			}
			return new SvgEl(tag, global.__curDoc);
		},
		createTextNode: (t) => ({ nodeType: 3, textContent: String(t), parentNode: null })
	};
}

function makeWindow(storeObj, lsOverride) {
	const ls = lsOverride || {
		getItem: (k) => (Object.prototype.hasOwnProperty.call(storeObj, k) ? storeObj[k] : null),
		setItem: (k, v) => { storeObj[k] = String(v); },
		removeItem: (k) => { delete storeObj[k]; }
	};
	return { localStorage: ls };
}

function loadFloorplan(win, doc) {
	return loadPlain(FP_SRC, ['baseclass', '_', 'window', 'document', 'L', 'rpc', 'ui'], {
		baseclass: { extend: (o) => o }, _: (s) => s, window: win, document: doc, L: {}, rpc: {}, ui: {}
	});
}
function loadSignalIe(win) {
	return loadPlain(SIG_SRC, ['baseclass', '_', 'window'], { baseclass: { extend: (o) => o }, _: (s) => s, window: win });
}
function loadCoverage(win, doc, signal_ie, floorplan) {
	return loadPlain(COV_SRC, ['baseclass', '_', 'window', 'document', 'floorplan', 'signal_ie'], {
		baseclass: { extend: (o) => o }, _: (s) => s, window: win, document: doc, floorplan, signal_ie
	});
}
function loadOverviewMergeFns(floorplan, api, doc) {
	const body = extractFunctions(OV_SRC, [
		'mergeSvgNode', 'slabLossBetween', 'buildCrossFloorSourceAttrs',
		'indexMergeNodes', 'mergeNodeTxPower', 'buildFloorMergePanelData', 'renderFloorMergePanelSvg'
	]);
	const factory = new Function('floorplan', 'api', 'document', 'window',
		body + '\nreturn { mergeSvgNode, slabLossBetween, buildFloorMergePanelData, renderFloorMergePanelSvg };');
	return factory(floorplan, api, doc, api.__win);
}

let passed = 0, failed = 0;
function test(name, fn) {
	return Promise.resolve().then(fn).then(() => {
		passed++;
		console.log('PASS ' + name);
	}, (e) => {
		failed++;
		console.error('FAIL ' + name + ' - ' + (e && e.stack ? e.stack : e));
	});
}

function collectAllAttrs(svg) {
	const vals = [];
	(function walk(n) {
		if (n.nodeType !== 1) return;
		Object.keys(n.attrs).forEach(k => vals.push(n.attrs[k]));
		n.childNodes.forEach(walk);
	})(svg);
	return vals;
}

function translateOf(el) {
	const t = el.getAttribute('transform') || '';
	const m = t.match(/translate\(\s*([-\d.eE]+)[\s,]+([-\d.eE]+)\s*\)/);
	return m ? { x: Number(m[1]), y: Number(m[2]) } : { x: 0, y: 0 };
}

(async function main() {
	/* Shared floorplan with 3 floors (1F, 2F, 3F), distinct template planIds. */
	const store = Object.create(null);
	const doc = makeDoc();
	const win = makeWindow(store);
	win.requestAnimationFrame = (cb) => setTimeout(cb, 0);
	const floorplan = loadFloorplan(win, doc);
	const signal_ie = loadSignalIe(win);
	const coverage = loadCoverage(win, doc, signal_ie, floorplan);

	const tpls = floorplan.listTemplates();
	assert.ok(tpls.length >= 3, 'at least 3 floor templates available');
	const pIds = [tpls[0].id, tpls[1].id, tpls[2].id];
	floorplan.replaceFloors([
		{ name: '1F', planId: pIds[0], heightM: 3, slab: 'concrete' },
		{ name: '2F', planId: pIds[1], heightM: 3, slab: 'concrete' },
		{ name: '3F', planId: pIds[2], heightM: 3, slab: 'concrete' }
	], 1);

	const routerNode = {
		node_id: 'node-2f-ap', __topoNodeKey: 'n:node-2f-ap',
		alias: 'MidRouter', online: true, role: 'controller',
		radios: [{ band: '5G', txpower: 20 }], mesh_links: [], clients: []
	};
	const posKey = 'n:node-2f-ap';

	function setupMidFloorRouter() {
		pIds.forEach(pid => floorplan.clearDevicePositions(pid));
		/* Position at (0.45, 0.42) of 2F's plan. */
		floorplan.saveDevicePositions({ [posKey]: { x: 0.45, y: 0.42, auto: false } }, pIds[1]);
	}

	await test('getFloorMerge defaults and setFloorMerge dedup / range / sort cleaning', () => {
		win.localStorage.removeItem('zmesh.fp.floor.merge.v1');
		assert.deepStrictEqual(floorplan.getFloorMerge(), { enabled: false, floors: [0, 1, 2] });
		assert.strictEqual(floorplan.setFloorMerge(true, [2, 0, 2, 99, -1, 1, 1.5, '0', null]), true);
		assert.deepStrictEqual(floorplan.getFloorMerge(), { enabled: true, floors: [0, 1, 2] });
		assert.strictEqual(floorplan.setFloorMerge(true, [0, 2]), true);
		assert.deepStrictEqual(floorplan.getFloorMerge(), { enabled: true, floors: [0, 2] });
	});

	await test('getFloorMerge/setFloorMerge empty & all-invalid arrays fall back to active floor', () => {
		floorplan.setActiveFloor(1);
		floorplan.setFloorMerge(true, []);
		assert.deepStrictEqual(floorplan.getFloorMerge(), { enabled: true, floors: [1] });
		floorplan.setFloorMerge(true, [99, -3, 1.2, '2']);
		assert.deepStrictEqual(floorplan.getFloorMerge(), { enabled: true, floors: [1] });
		/* Non-array persisted floors falls back to all floor indices. */
		store['zmesh.fp.floor.merge.v1'] = JSON.stringify({ enabled: false, floors: 'bad' });
		assert.deepStrictEqual(floorplan.getFloorMerge(), { enabled: false, floors: [0, 1, 2] });
		store['zmesh.fp.floor.merge.v1'] = '{broken json';
		assert.deepStrictEqual(floorplan.getFloorMerge(), { enabled: false, floors: [0, 1, 2] });
	});

	await test('getFloorMerge/setFloorMerge tolerate localStorage throwing', () => {
		const realLs = win.localStorage;
		win.localStorage = {
			getItem() { throw new Error('SecurityError: localStorage blocked'); },
			setItem() { throw new Error('QuotaExceededError'); },
			removeItem() {}
		};
		let got, setRes;
		assert.doesNotThrow(() => { got = floorplan.getFloorMerge(); });
		assert.deepStrictEqual(got, { enabled: false, floors: [0, 1, 2] });
		assert.doesNotThrow(() => { setRes = floorplan.setFloorMerge(true, [0, 2]); });
		assert.strictEqual(setRes, false);
		win.localStorage = realLs;
	});

	/* Load merge helpers from overview.js (async renderFloorMergePanelSvg uses api.loadCoverage). */
	const ov = loadOverviewMergeFns(floorplan, {
		__win: win,
		loadCoverage: () => Promise.resolve(coverage)
	}, doc);

	await test('slabLossBetween exact values: adjacent 18, 2 slabs 36, same floor 0, symmetric, mixed slabs', () => {
		const items = floorplan.listFloors().items;
		assert.strictEqual(ov.slabLossBetween(items, 0, 1), 18);
		assert.strictEqual(ov.slabLossBetween(items, 1, 2), 18);
		assert.strictEqual(ov.slabLossBetween(items, 0, 2), 36);
		assert.strictEqual(ov.slabLossBetween(items, 2, 0), 36);
		assert.strictEqual(ov.slabLossBetween(items, 1, 1), 0);
		const mixed = [
			{ slab: 'concrete' }, { slab: 'wood' }, { slab: 'concrete' }
		];
		/* Slab between floor k and k+1 is floor k+1's slab: wood 7 + concrete 18. */
		assert.strictEqual(ov.slabLossBetween(mixed, 0, 2), 25);
	});

	await test('buildFloorMergePanelData: 2F-only router yields cross_floor_slab on 1F & 3F with dz_m>0 and correct slab loss', () => {
		setupMidFloorRouter();
		floorplan.setActiveFloor(1);
		const stAll = floorplan.listFloors();
		const nodes = [routerNode];
		const out = {};
		for (const idx of [0, 1, 2]) {
			const plan = floorplan.getTemplate(pIds[idx]);
			const d = ov.buildFloorMergePanelData(idx, plan, nodes, stAll);
			const tel = signal_ie.collectTelemetry(d.covNodes, d.placements, plan);
			out[idx] = { d, tel };
		}
		/* 2F panel: exactly one local source at the saved position. */
		assert.strictEqual(out[1].tel.sources.length, 1);
		assert.notStrictEqual(out[1].tel.sources[0].source, signal_ie.SOURCE_CROSS_FLOOR || 'cross_floor_slab');
		const plan2 = floorplan.getTemplate(pIds[1]);
		assert.ok(Math.abs(out[1].tel.sources[0].x - 0.45 * plan2.width) < 1e-6);
		assert.ok(Math.abs(out[1].tel.sources[0].y - 0.42 * plan2.height) < 1e-6);

		/* 1F & 3F panels: cross_floor_slab from 2F with 18 dB slab loss and dz_m = 3 m. */
		for (const idx of [0, 2]) {
			const srcs = out[idx].tel.sources;
			assert.strictEqual(srcs.length, 1, 'floor ' + idx + ' has 1 cross source');
			assert.strictEqual(srcs[0].source, 'cross_floor_slab');
			assert.strictEqual(srcs[0].slabLossDb, 18);
			assert.strictEqual(srcs[0].dzM, 3);
			assert.ok(srcs[0].dzM > 0);
			const crossCn = out[idx].d.covNodes.find(n => n.floor_delta !== undefined);
			assert.ok(crossCn, 'cross node carries floor_delta');
			assert.strictEqual(crossCn.slab_loss_db, 18);
			assert.strictEqual(crossCn.floor_delta, 1 - idx);
		}

		/* Local 2F RSSI stronger than cross-floor 1F/3F RSSI at every room sample. */
		const localSources = out[1].tel.sources;
		const cross0 = out[0].tel.sources, cross2 = out[2].tel.sources;
		for (const plan of [floorplan.getTemplate(pIds[0]), floorplan.getTemplate(pIds[2])]) {
			const evLoc = signal_ie.createFieldEvaluator(plan, localSources);
			const ev0 = signal_ie.createFieldEvaluator(plan, cross0);
			const ev2 = signal_ie.createFieldEvaluator(plan, cross2);
			for (const rm of plan.rooms) {
				const x = rm.x + rm.w * 0.5, y = rm.y + rm.h * 0.5;
				assert.ok(evLoc.bestRssiAt(x, y) > ev0.bestRssiAt(x, y), '2F local RSSI > 1F cross RSSI');
				assert.ok(evLoc.bestRssiAt(x, y) > ev2.bestRssiAt(x, y), '2F local RSSI > 3F cross RSSI');
			}
		}
	});

	await test('buildFloorMergePanelData pins local placement key even when pk differs from node __topoNodeKey', () => {
		pIds.forEach(pid => floorplan.clearDevicePositions(pid));
		/* Saved under bare node_id while topology node carries __topoNodeKey = n:... */
		floorplan.saveDevicePositions({ 'node-2f-ap': { x: 0.3, y: 0.35, auto: false } }, pIds[1]);
		const stAll = floorplan.listFloors();
		const plan1 = floorplan.getTemplate(pIds[1]);
		const d1 = ov.buildFloorMergePanelData(1, plan1, [routerNode], stAll);
		const tel1 = signal_ie.collectTelemetry(d1.covNodes, d1.placements, plan1);
		assert.strictEqual(tel1.sources.length, 1, 'local source located despite bare node_id position key');
		assert.ok(Math.abs(tel1.sources[0].x - 0.3 * plan1.width) < 1e-6);
		/* Cross-floor AP positioned under bare key is also matched on 1F. */
		const plan0 = floorplan.getTemplate(pIds[0]);
		const d0 = ov.buildFloorMergePanelData(0, plan0, [routerNode], stAll);
		const tel0 = signal_ie.collectTelemetry(d0.covNodes, d0.placements, plan0);
		assert.strictEqual(tel0.sources.length, 1);
		assert.strictEqual(tel0.sources[0].source, 'cross_floor_slab');
	});

	function assertNoNaNAndCleanLabels(svg, plan) {
		const bad = collectAllAttrs(svg).filter(v => /NaN|Infinity/.test(v));
		assert.deepStrictEqual(bad, [], 'no NaN/Infinity SVG attributes');
		assert.strictEqual(svg.querySelectorAll('.zmesh-fp-label-layer').length, 1, 'exactly 1 label layer');
		const labelGroups = svg.querySelectorAll('.zmesh-fp-label-group');
		assert.strictEqual(labelGroups.length, plan.rooms.length, 'room label count equals room count');
		const seenIds = new Set();
		for (const g of labelGroups) {
			const rid = g.getAttribute('data-room-id');
			assert.ok(!seenIds.has(rid), 'no duplicate room label id ' + rid);
			seenIds.add(rid);
			const chip = g.querySelector('.zmesh-fp-label-chip');
			assert.ok(chip, 'label chip exists');
			const tr = translateOf(g);
			const x = Number(chip.getAttribute('x')) + tr.x;
			const y = Number(chip.getAttribute('y')) + tr.y;
			const w = Number(chip.getAttribute('width')), h = Number(chip.getAttribute('height'));
			assert.ok(isFinite(x) && isFinite(y) && isFinite(w) && isFinite(h), 'finite label rect');
			assert.ok(x >= -0.5 && y >= -0.5 && x + w <= 1000 + 0.5 && y + h <= 680 + 0.5, 'label inside viewBox');
		}
	}

	await test('renderFloorMergePanelSvg renders heat + cross markers in 2D and 3D without NaN or accumulation', async () => {
		setupMidFloorRouter();
		floorplan.setActiveFloor(1);
		floorplan.setFloorMerge(true, [0, 1, 2]);
		floorplan.setCoverageEnabled(true);
		const stAll = floorplan.listFloors();
		for (const iso of [false, true]) {
			floorplan.setView3D(iso);
			for (const idx of [0, 1, 2]) {
				const plan = floorplan.getTemplate(pIds[idx]);
				const svg = ov.renderFloorMergePanelSvg(idx, plan, [routerNode], stAll);
				await svg._zmeshMergeRefresh();
				/* Repeat refresh several times to verify idempotency. */
				for (let k = 0; k < 4; k++) await svg._zmeshMergeRefresh();
				assertNoNaNAndCleanLabels(svg, plan);
				assert.strictEqual(svg.querySelectorAll('.zmesh-fp-merge-markers').length, 1, 'single markers group');
				assert.strictEqual(svg.querySelectorAll('.zmesh-fp-coverage-heat').length, 1, 'single heat layer');
				const sources = (svg._zmeshCoverage && svg._zmeshCoverage.sources) || [];
				if (idx === 1) {
					assert.strictEqual(sources.length, 1);
					assert.notStrictEqual(sources[0].source, 'cross_floor_slab');
					assert.strictEqual(svg.querySelectorAll('.zmesh-fp-merge-src-local').length, 1);
					assert.strictEqual(svg.querySelectorAll('.zmesh-fp-merge-src-cross').length, 0);
				} else {
					assert.strictEqual(sources.length, 1);
					assert.strictEqual(sources[0].source, 'cross_floor_slab');
					assert.strictEqual(sources[0].slabLossDb, 18);
					assert.strictEqual(sources[0].dzM, 3);
					assert.strictEqual(svg.querySelectorAll('.zmesh-fp-merge-src-cross').length, 1);
				}
				if (iso) {
					assert.strictEqual(svg.getAttribute('data-iso'), '1');
					/* Cross/local markers projected with iso matrix, distinct from 2D plan coords. */
					const localCircles = svg.querySelectorAll('.zmesh-fp-merge-src-local');
					if (localCircles.length) {
						const cx = Number(localCircles[0].getAttribute('cx'));
						const cy = Number(localCircles[0].getAttribute('cy'));
						assert.ok(isFinite(cx) && isFinite(cy));
						assert.notStrictEqual(cx, 0.45 * plan.width, 'marker projected in iso mode');
					}
				}
			}
		}
		floorplan.setView3D(false);
	});

	await test('subset [0,1] merge renders 2 panels worth of sources; coverage toggle on/off removes and restores heat without stacking', async () => {
		setupMidFloorRouter();
		floorplan.setFloorMerge(true, [0, 1]);
		assert.deepStrictEqual(floorplan.getFloorMerge().floors, [0, 1]);
		const stAll = floorplan.listFloors();
		const plan0 = floorplan.getTemplate(pIds[0]);
		const svg0 = ov.renderFloorMergePanelSvg(0, plan0, [routerNode], stAll);
		await svg0._zmeshMergeRefresh();
		/* Simulate 10 coverage toggles on the same SVG element. */
		for (let i = 0; i < 10; i++) {
			floorplan.setCoverageEnabled(false);
			await svg0._zmeshMergeRefresh();
			assert.strictEqual(svg0.querySelectorAll('.zmesh-fp-coverage-heat').length, 0, 'heat removed when coverage off');
			floorplan.setCoverageEnabled(true);
			await svg0._zmeshMergeRefresh();
			assert.strictEqual(svg0.querySelectorAll('.zmesh-fp-coverage-heat').length, 1, 'single heat when re-enabled');
		}
		assert.strictEqual(svg0.querySelectorAll('.zmesh-fp-merge-markers').length, 1, 'markers not stacked after toggles');
		assert.strictEqual(svg0.querySelectorAll('.zmesh-fp-label-layer').length, 1, 'labels not stacked after toggles');
		const srcs = svg0._zmeshCoverage.sources;
		assert.strictEqual(srcs.length, 1);
		assert.strictEqual(srcs[0].source, 'cross_floor_slab');
		/* Two-slab cross attenuation check: router on 3F seen from 1F incurs 36 dB. */
		pIds.forEach(pid => floorplan.clearDevicePositions(pid));
		floorplan.saveDevicePositions({ [posKey]: { x: 0.5, y: 0.5, auto: false } }, pIds[2]);
		const d1f = ov.buildFloorMergePanelData(0, plan0, [routerNode], stAll);
		const cross3 = d1f.covNodes.find(n => n.floor_delta !== undefined);
		assert.strictEqual(cross3.slab_loss_db, 36);
	});

	await test('merge enabled/disabled switching via floorplan API round-trips cleanly', () => {
		assert.strictEqual(floorplan.setFloorMerge(true, [0, 1, 2]), true);
		assert.strictEqual(floorplan.getFloorMerge().enabled, true);
		assert.strictEqual(floorplan.setFloorMerge(false, [0, 1, 2]), true);
		assert.strictEqual(floorplan.getFloorMerge().enabled, false);
	});

	console.log('\nFloor merge suite: ' + passed + ' passed, ' + failed + ' failed');
	if (failed) process.exitCode = 1;
})();
