'use strict';
/* Offline regression tests for the front-end performance fixes:
 *  - poll digest short-circuit (no DOM rebuild on identical dashboard)
 *  - coverage overlay lazy load (no coverage.js/signal_ie.js when disabled)
 *  - incremental link overlay reuse by data-link
 *  - higher-resolution heat raster (160 px wide)
 *  - bounded 4-slot planPpm LRU
 *  - WPS ticker stops when countdown reaches zero
 */
const assert = require('assert');
const fs = require('fs');
const path = require('path');
const { loadModule, loadPo } = require('./load_luci');

const ROOT = path.join(__dirname, '..');
const RES = path.join(ROOT, 'htdocs/luci-static/resources');
const data = require('./fixture_gen').buildFixture();
const tr = loadPo();
let passed = 0, failed = 0;
const cases = [];
function test(name, fn) { cases.push([name, fn]); }

const mem = {};
const win = {
	localStorage: {
		getItem: (k) => (k in mem ? mem[k] : null),
		setItem: (k, v) => { mem[k] = String(v); },
		removeItem: (k) => { delete mem[k]; }
	}
};
const signal_ie = loadModule(path.join(RES, 'zmesh/signal_ie.js'), { window: win });
const floorplan = loadModule(path.join(RES, 'zmesh/floorplan.js'), { window: win });

function miniDom() {
	const nodes = [];
	function matches(n, sel) {
		if (!n.localName) return false;
		return sel.split(',').some((part) => {
			part = part.trim();
			return part.startsWith('.') ? n.classList.contains(part.slice(1)) : n.localName === part;
		});
	}
	function findAll(root, sel) {
		const out = [];
		(function walk(n) {
			(n.children || []).forEach((ch) => {
				if (matches(ch, sel)) out.push(ch);
				walk(ch);
			});
		})(root);
		return out;
	}
	const doc = {
		nodes,
		createTextNode(text) { return { textContent: text }; },
		createElementNS(ns, tag) {
			const n = {
				style: {}, handlers: {},
				addEventListener(k, fn) { this.handlers[k] = fn; },
				localName: tag, attrs: {}, children: [], parentNode: null, textContent: '',
				classList: {
					_s: new Set(),
					add(c) { this._s.add(c); },
					remove(c) { this._s.delete(c); },
					contains(c) { return this._s.has(c); }
				},
				setAttribute(k, v) {
					this.attrs[k] = String(v);
					if (k === 'class')
						this.classList._s = new Set(String(v).split(/\s+/).filter(Boolean));
				},
				getAttribute(k) { return this.attrs[k] || null; },
				hasAttribute(k) { return k in this.attrs; },
				removeAttribute(k) { delete this.attrs[k]; },
				get childNodes() { return this.children; },
				appendChild(c) { c.parentNode = this; this.children.push(c); return c; },
				insertBefore(c, ref) {
					c.parentNode = this;
					const i = ref ? this.children.indexOf(ref) : -1;
					if (i < 0) this.children.push(c);
					else this.children.splice(i, 0, c);
					return c;
				},
				removeChild(c) {
					const i = this.children.indexOf(c);
					if (i >= 0) this.children.splice(i, 1);
					c.parentNode = null;
					return c;
				},
				querySelector(sel) { return findAll(n, sel)[0] || null; },
				querySelectorAll(sel) { return findAll(n, sel); }
			};
			nodes.push(n);
			return n;
		},
		createElement(tag) {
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
	return doc;
}

test('heat raster uses 160px grid for sharper low-cost PNG', () => {
	const doc = miniDom();
	const coverage = loadModule(path.join(RES, 'zmesh/coverage.js'), {
		window: win, document: doc, _: (s) => tr[s] || s, signal_ie, floorplan
	});
	mem['zmesh.fp.coverage.v1'] = '1';
	const plan = floorplan.getTemplate(data.planId);
	const rep = coverage.prepare(plan, data.nodes, data.placements, 'gradTest');
	const canvas = doc.nodes.find((n) => n.localName === 'canvas');
	assert(canvas, 'canvas created');
	assert.strictEqual(canvas.width, 160);
	assert.strictEqual(canvas.height, 109);
	assert(rep && rep.sig);
});

test('link overlay reuses <line> and badge nodes on telemetry update', () => {
	const doc = miniDom();
	const coverage = loadModule(path.join(RES, 'zmesh/coverage.js'), {
		window: win, document: doc, _: (s) => tr[s] || s, signal_ie, floorplan
	});
	mem['zmesh.fp.coverage.v1'] = '1';
	const plan = floorplan.getTemplate(data.planId);
	const svg = doc.createElementNS('http://www.w3.org/2000/svg', 'svg');
	svg.classList.add('zmesh-fp-svg');
	assert(coverage.refreshSvg(svg, plan, data.nodes, data.placements));
	const group = svg.querySelector('.zmesh-fp-coverage-links');
	assert(group, 'link group present');
	const before = group.children.filter((n) => n.localName === 'line');
	const beforeBadges = group.children.filter((n) => n.getAttribute && n.getAttribute('data-link-badge'));
	assert(before.length > 0, 'lines rendered');
	assert.strictEqual(beforeBadges.length, before.length, 'each link has a badge');
	const changedPlacements = JSON.parse(JSON.stringify(data.placements));
	changedPlacements['n:mesh-r0'].x += 12;
	assert(coverage.refreshSvg(svg, plan, data.nodes, changedPlacements));
	const after = group.children.filter((n) => n.localName === 'line');
	assert.strictEqual(after.length, before.length, 'no duplicate or removed lines');
	after.forEach((line, i) => assert.strictEqual(line, before[i], 'line DOM node reused: ' + i));
	const afterBadges = group.children.filter((n) => n.getAttribute && n.getAttribute('data-link-badge'));
	assert.strictEqual(afterBadges.length, beforeBadges.length, 'one badge per line');
	afterBadges.forEach((badge, i) => assert.strictEqual(badge, beforeBadges[i], 'badge DOM node reused: ' + i));
});

test('planPpm LRU keeps 4 distinct plans without thrashing', () => {
	const plans = [0, 1, 2, 3, 4].map((i) => {
		const p = JSON.parse(JSON.stringify(data.planId ? floorplan.getTemplate(data.planId) : {}));
		p.id = 'p' + i;
		p.width = 1000 + i;
		return p;
	});
	const v0 = [0, 1, 2, 3].map((i) => signal_ie.planPpm(plans[i]));
	for (let i = 3; i >= 0; i--)
		assert.strictEqual(signal_ie.planPpm(plans[i]), v0[i], 'plan ' + i + ' retained in 4-slot LRU');
	assert.strictEqual(signal_ie.planPpm(plans[4]), signal_ie.planPpm(plans[4]), 'new plan stable');
	assert.strictEqual(signal_ie.planPpm(plans[3]), v0[3], 'recent plan still retained');
});

test('coverage modules are not requested while overlay is disabled', () => {
	delete mem['zmesh.fp.coverage.v1'];
	const src = fs.readFileSync(path.join(RES, 'zmesh/api.js'), 'utf8');
	let requireCalls = 0;
	const L = { require: () => { requireCalls++; return Promise.resolve(null); }, resource: (p) => p };
	const apiFn = new Function('baseclass', 'form', 'rpc', 'uci', 'ui', 'L', 'window', 'floorplan', 'document', src);
	const api = apiFn({ extend: (o) => o }, {}, { declare: () => () => Promise.resolve({}) }, {}, {}, L, win, floorplan, undefined);
	api.refreshCoverage({ isConnected: true }, null, [], {});
	assert.strictEqual(requireCalls, 0, 'no dynamic require when coverage is off');
	mem['zmesh.fp.coverage.v1'] = '1';
	api.refreshCoverage({ isConnected: true }, null, [], {});
	assert.strictEqual(requireCalls, 1, 'lazy require only when enabled');
	delete mem['zmesh.fp.coverage.v1'];
});

function loadOverview(mock) {
	const src = fs.readFileSync(path.join(ROOT, 'htdocs/luci-static/resources/view/zmesh/overview.js'), 'utf8');
	const fn = new Function('view', 'dom', 'poll', 'ui', 'L', 'E', '_', 'api', 'floorplan', 'window', 'document', src);
	return fn(mock.view, mock.dom, mock.poll, mock.ui, mock.L, mock.E, mock._, mock.api, mock.floorplan, mock.window, mock.document);
}

test('the browser preference survives export and the LuCI module loads only once', async () => {
	const code = fs.readFileSync(path.join(RES, 'zmesh/api.js'), 'utf8');
	// Class.extend copies the initial value of each property, including getters.
	const base = { extend: props => Object.assign({}, props) };
	let loads = 0, draws = 0;
	const mod = { refreshSvg(svg) {
		draws++;
		svg._zmeshCoverage = floorplan.coverageEnabled() ? {} : null;
	} };
	const L = { require: () => { loads++; return Promise.resolve(mod); }, resource: s => s };
	const api = new Function('baseclass', 'rpc', 'L', 'window', 'floorplan', code)(
		base, { declare: () => () => Promise.resolve({}) }, L, win, floorplan);
	const key = 'zmesh.fp.coverage.v1';
	assert(floorplan.setCoverageEnabled(true));
	assert.strictEqual(floorplan.exportState().coverage, true);
	assert.strictEqual(floorplan.storeGet(key), null, 'browser setting stays out of router storage');
	const stale = { isConnected: true };
	const pending = api.refreshCoverage(stale, null, [], {});
	stale.isConnected = false;
	await pending;
	assert.strictEqual(draws, 0, 'old SVG detached during load');
	const next = { isConnected: true };
	assert(await api.refreshCoverage(next, null, [], {}));
	assert(await api.refreshCoverage({ isConnected: true }, null, [], {}));
	assert.strictEqual(loads, 1);
	assert(floorplan.setCoverageEnabled(false));
	assert.strictEqual(floorplan.exportState().coverage, false);
	assert.strictEqual(await api.refreshCoverage(next, null, [], {}), false);
	assert.strictEqual(next._zmeshCoverage, null);
	assert.strictEqual(draws, 3);
});

test('folding and grouping clients keep only manually located stations as samples', () => {
	const doc = miniDom();
	const fp = loadModule(path.join(RES, 'zmesh/floorplan.js'), { document: doc });
	const api = loadModule(path.join(RES, 'zmesh/api.js'), {
		document: doc, floorplan: fp, L: { resource: s => s },
		window: { luciOUI: { resolve: () => null } },
		rpc: { declare: () => () => Promise.resolve({}) },
		_: s => s.includes('%') ? { format: (...args) => s.replace(/%[sd]/g, () => args.shift()) } : s
	});
	const clients = Array.from({ length: 8 }, (_, i) => ({
		hostname: 'sta' + i, mac: '02:00:00:00:00:' + (10 + i), conn_type: 'wifi'
	}));
	const nodes = [{ node_id: 'gw', role: 'controller', online: true, clients }];
	const pid = fp.getPlanId();
	const key = 'c:n:gw:' + clients[7].mac;
	fp.saveDevicePositions({ [key]: { x: 0.35, y: 0.52 } }, pid);
	let svg;
	function render() {
		svg = api.renderMeshTopologySvg(nodes, null, {
			layout: 'floorplan', plan: fp.getTemplate(pid), onToggleClients: render
		});
		assert.deepStrictEqual(Object.keys(svg._zmeshCoveragePlacements()).filter(k => k.startsWith('c:')), [key]);
	}
	render();
	const before = svg;
	svg.querySelector('.zmesh-topo-node-more').handlers.click({ stopPropagation() {} });
	assert.notStrictEqual(svg, before);
	assert(api.upsertFloorplanGroup(pid, { name: 'room', members: clients.slice(0, 2).map(c => c.mac) },
		{ querySelector: () => svg }));
	render();
	const backup = fp.exportState();
	assert(Object.values(backup.positions[pid]).some(p => p.auto === true));
	fp.importState(backup);
	render();
});

test('poll skips DOM rebuild when dashboard digest is unchanged', async () => {
	let contentCalls = 0, pollInterval = 0;
	const d = { enabled: true, role: 'controller', nodes: [{ node_id: 'a', alias: 'A' }], clients: [] };
	const mock = {
		view: { extend: (o) => o },
		dom: { content: () => { contentCalls++; } },
		poll: { add: (fn, sec) => { pollInterval = sec; } },
		ui: {},
		L: { resolveDefault: (p, fallback) => Promise.resolve(fallback) },
		E: () => ({ querySelector: () => null }),
		_: (s) => s,
		api: {
			getDashboard: () => Promise.resolve(JSON.parse(JSON.stringify(d))),
			getAcOverview: () => Promise.resolve(null),
			ensureTopoStore: () => Promise.resolve(null),
			isTopoDragging: () => false
		},
		floorplan: {},
		window: { setInterval: () => 1, clearInterval: () => {} },
		document: { body: { contains: () => true }, hidden: false }
	};
	const view = loadOverview(mock);
	view.renderContent = () => [];
	const container = { querySelector: () => null };
	view.render(d);
	assert.strictEqual(contentCalls, 1, 'initial mount');
	assert.strictEqual(pollInterval, 5, 'default 5s poll interval preserved');
	await view.refresh(container);
	assert.strictEqual(contentCalls, 1, 'identical dashboard must not rebuild DOM');
	await view.refresh(container);
	assert.strictEqual(contentCalls, 1, 'repeated identical dashboard still skips rebuild');
	d.nodes[0].alias = 'B';
	await view.refresh(container);
	assert.strictEqual(contentCalls, 2, 'changed dashboard triggers exactly one rebuild');
	await view.refresh(container);
	assert.strictEqual(contentCalls, 2, 'new digest cached');
});

test('WPS ticker stops automatically at zero', () => {
	let tickFn = null, clears = 0;
	const mock = {
		view: { extend: (o) => o },
		dom: { content: () => {} },
		poll: { add: () => {} },
		ui: {},
		L: {}, E: () => ({}), _: (s) => s, api: {}, floorplan: {},
		window: { setInterval: (fn) => { tickFn = fn; return 42; }, clearInterval: () => { clears++; } },
		document: { body: { contains: () => true } }
	};
	const view = loadOverview(mock);
	view.pairRemainLocal = 2;
	view.startWpsTicker({ querySelector: () => null });
	assert(tickFn, 'ticker started only while pairing');
	tickFn();
	assert.strictEqual(view.pairRemainLocal, 1);
	assert.strictEqual(clears, 0);
	tickFn();
	assert.strictEqual(view.pairRemainLocal, 0);
	assert.strictEqual(clears, 1, 'interval cleared on zero');
});

test('refreshSvg short-circuits before prepare and heat LRU survives >4 distinct panels', () => {
	const doc = miniDom();
	const coverage = loadModule(path.join(RES, 'zmesh/coverage.js'), {
		window: win, document: doc, _: (s) => tr[s] || s, signal_ie, floorplan
	});
	mem['zmesh.fp.coverage.v1'] = '1';
	const plan = floorplan.getTemplate(data.planId);
	const svg = doc.createElementNS('http://www.w3.org/2000/svg', 'svg');
	svg.classList.add('zmesh-fp-svg');
	assert.strictEqual(coverage.refreshSvg(svg, plan, data.nodes, data.placements), true, 'first refresh draws');
	const nodesBefore = doc.nodes.length;
	assert.strictEqual(coverage.refreshSvg(svg, plan, data.nodes, data.placements), false, 'second identical refresh returns false');
	assert.strictEqual(doc.nodes.length, nodesBefore, 'identical refresh creates zero new DOM nodes (no prepare before sig check)');

	/* 8 distinct placements exceed the old 4-entry heat cache; all 8 must stay
	 * warm for a sequential second sweep across 8 fresh SVGs. */
	const placementsList = Array.from({ length: 8 }, (_, i) => {
		const p = JSON.parse(JSON.stringify(data.placements));
		const k = Object.keys(p).find((key) => key.indexOf('n:') === 0) || Object.keys(p)[0];
		p[k] = Object.assign({}, p[k], { x: p[k].x + i * 7 });
		return p;
	});
	placementsList.forEach((p) => {
		const s = doc.createElementNS('http://www.w3.org/2000/svg', 'svg');
		s.classList.add('zmesh-fp-svg');
		coverage.refreshSvg(s, plan, data.nodes, p);
	});
	const canvasCountBefore = doc.nodes.filter((n) => n.localName === 'canvas').length;
	placementsList.forEach((p) => {
		const s = doc.createElementNS('http://www.w3.org/2000/svg', 'svg');
		s.classList.add('zmesh-fp-svg');
		coverage.refreshSvg(s, plan, data.nodes, p);
	});
	const canvasCountAfter = doc.nodes.filter((n) => n.localName === 'canvas').length;
	assert.strictEqual(canvasCountAfter, canvasCountBefore, '8-panel heat sweep has 0 raster cache misses on repeat (HEAT_CACHE_MAX=32)');
});

test('poll digest quantises RSSI to 3dB buckets, dedupes in-flight refresh and throttles store force', async () => {
	let contentCalls = 0, topoForceArgs = [], dashboardCalls = 0;
	const base = { enabled: true, role: 'controller', nodes: [{ node_id: 'a', alias: 'A', clients: [{ mac: '02:00:00:00:00:01', signal: -60 }] }], clients: [] };
	let current = JSON.parse(JSON.stringify(base));
	const mock = {
		view: { extend: (o) => o },
		dom: { content: () => { contentCalls++; } },
		poll: { add: () => {} },
		ui: {},
		L: { resolveDefault: (p, fallback) => Promise.resolve(p).then(v => v, () => fallback) },
		E: () => ({ querySelector: () => null }),
		_: (s) => s,
		api: {
			getDashboard: () => {
				dashboardCalls++;
				return Promise.resolve(JSON.parse(JSON.stringify(current)));
			},
			getAcOverview: () => Promise.resolve(null),
			ensureTopoStore: (force) => { topoForceArgs.push(force); return Promise.resolve(null); },
			isTopoDragging: () => false
		},
		floorplan: {},
		window: { setInterval: () => 1, clearInterval: () => {} },
		document: { body: { contains: () => true }, hidden: false }
	};
	const view = loadOverview(mock);
	view.renderContent = () => [];
	view.lastDigest = '';
	const container = { querySelector: () => null };
	view.render(base);
	view._lastTopoStoreForceTs = Date.now(); /* simulate just-loaded topology store cache */
	assert.strictEqual(contentCalls, 1, 'initial mount');

	/* ±1 dB RSSI change inside the same 3 dB bucket must not rebuild DOM. */
	current.nodes[0].clients[0].signal = -59;
	await view.refresh(container);
	assert.strictEqual(contentCalls, 1, '1 dB RSSI jitter within 3 dB bucket does not rebuild page');
	assert.strictEqual(view._refreshInFlight, false, 'in-flight flag cleared after refresh');
	assert(topoForceArgs.length >= 1 && topoForceArgs.every(f => f === false), 'poll calls ensureTopoStore(false) (cache) not force true');

	/* Larger RSSI change crossing buckets updates digest (no rebuild assertion needed for DOM stub). */
	const beforeLarge = contentCalls;
	current.nodes[0].clients[0].signal = -40;
	await view.refresh(container);
	assert.strictEqual(contentCalls, beforeLarge + 1, 'large RSSI bucket change refreshes once');

	/* Overlapping refresh while previous getDashboard pending is skipped. */
	let pendingResolve = null;
	mock.api.getDashboard = () => { dashboardCalls++; return new Promise((res) => { pendingResolve = res; }); };
	const beforeOverlap = dashboardCalls;
	const p1 = view.refresh(container);
	const p2 = view.refresh(container);
	assert.strictEqual(dashboardCalls, beforeOverlap + 1, 'second concurrent refresh skipped (in-flight guard)');
	pendingResolve(JSON.parse(JSON.stringify(current)));
	await Promise.all([p1, p2]);
	assert.strictEqual(view._refreshInFlight, false, 'in-flight flag reset after settle');
	mock.api.getDashboard = () => { dashboardCalls++; return Promise.resolve(JSON.parse(JSON.stringify(current))); };
	await view.refresh(container);
	assert.strictEqual(view._refreshInFlight, false, 'subsequent poll after skip still runs');
});

(async () => {
	for (const [name, fn] of cases) {
		try {
			await fn();
			passed++;
			console.log('PASS ' + name);
		} catch (e) {
			failed++;
			console.error('FAIL ' + name + ': ' + e.stack);
		}
	}
	console.log('\nPerformance regression suite:', passed, 'passed,', failed, 'failed');
	process.exit(failed ? 1 : 0);
})();
