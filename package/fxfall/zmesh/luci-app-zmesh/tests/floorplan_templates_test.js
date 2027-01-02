// SPDX-License-Identifier: GPL-2.0-only
// Offline regression suite for the 27 v4 built-in floorplan templates
// (CONTRACT_v4.md §2-§5-E). Run: node tests/floorplan_templates_test.js

'use strict';
const assert = require('assert');
const fs = require('fs');
const path = require('path');
const { loadModule } = require('./load_luci.js');

const PKG = path.resolve(__dirname, '..');
const TPL_PATH = path.join(PKG, 'htdocs/luci-static/resources/zmesh/floorplan_templates.js');
const FP_PATH = path.join(PKG, 'htdocs/luci-static/resources/zmesh/floorplan.js');
const OVERVIEW_PATH = path.join(PKG, 'htdocs/luci-static/resources/view/zmesh/overview.js');
const PO_PATH = path.join(PKG, 'po/zh_Hans/zmesh.po');
const POT_PATH = path.join(PKG, 'po/templates/zmesh.pot');

let passed = 0, failed = 0;
function test(name, fn) {
	try { fn(); passed++; console.log('PASS ' + name); }
	catch (e) { failed++; console.error('FAIL ' + name + ' -> ' + (e && e.message ? e.message : e)); }
}

/* CONTRACT_v4.md §4, verbatim:
 * [id, category, name, subtitle, area, plotArea, height] */
const CONTRACT = [
	['studio', 'apartment', 'Studio', 'Open-plan · 1 room', 38, null, 680],
	['onebed', 'apartment', '1-Bedroom', '1 bedroom · 1 living room', 56, null, 680],
	['twobed', 'apartment', '2-Bedroom', '2 bedrooms · 1 living room', 82, null, 680],
	['threebed', 'apartment', '3-Bedroom', '3 bedrooms · 2 halls', 112, null, 680],
	['fourbed', 'apartment', '4-Bedroom', '4 bedrooms · 2 halls · 2 baths', 136, null, 680],
	['duplex', 'duplex', 'Duplex', 'Two floors · living + 3 rooms', 148, null, 680],
	['apt-1b-loft', 'apartment', '1-Bedroom Loft', 'Compact loft · split level', 48, null, 820],
	['apt-2b-southnorth', 'apartment', '2-Bedroom South-North', 'Cross-ventilated · 2 halls', 89, null, 680],
	['apt-2b-corner', 'apartment', '2-Bedroom Corner', 'Corner balcony · 2 beds', 94, null, 680],
	['apt-3b2w', 'apartment', '3-Bedroom 2-Bath', 'Master suite · 2 halls', 124, null, 680],
	['apt-3b-compact', 'apartment', 'Compact 3-Bedroom', 'Efficient 3 beds · 1 bath', 98, null, 680],
	['apt-4b3w', 'apartment', '4-Bedroom 3-Bath', 'Dual balconies · 3 baths', 158, null, 680],
	['apt-5b-large', 'apartment', '5-Bedroom Large Flat', 'Grand living room · 3 baths', 186, null, 680],
	['cty-rural-3bay', 'courtyard', 'Rural Three-Bay House', 'Central hall · front yard', 96, 240, 820],
	['cty-rural-2courtyard', 'courtyard', 'Rural Two-Courtyard House', 'Front & rear yards', 142, 360, 820],
	['cty-rural-lshape', 'courtyard', 'Rural L-Shaped Courtyard', 'Main house · east wing', 118, 280, 820],
	['cty-rural-3wing', 'courtyard', 'Rural Three-Wing Courtyard', 'Main & side wings · central yard', 168, 380, 820],
	['cty-selfbuilt-2f', 'courtyard', 'Two-Story Self-Built House', 'Two levels · yard & terrace', 190, 260, 820],
	['cty-selfbuilt-3f', 'courtyard', 'Three-Story Self-Built House', 'Three levels · roof terrace', 260, 280, 820],
	['cty-selfbuilt-shop', 'courtyard', 'Front Shop & Rear Home', 'Street shop · rear courtyard', 150, 220, 680],
	['cty-cottage-small', 'courtyard', 'Small Farmhouse Yard', '2 beds · kitchen garden', 68, 160, 680],
	['dup-3b-void', 'duplex', '3-Bedroom Void Duplex', 'Double-height living · 3 beds', 176, null, 680],
	['dup-4b-2w', 'duplex', '4-Bedroom Duplex', 'Two levels · 2 baths', 210, null, 680],
	['dup-loft-1b', 'duplex', '1-Bedroom Loft Duplex', 'Open living · upper bedroom', 52, null, 820],
	['dup-penthouse', 'duplex', 'Penthouse Duplex', 'Two levels · roof terrace', 168, null, 680],
	['sp-townhouse', 'special', 'Townhouse', 'Three levels · small yard', 198, 220, 820],
	['sp-shop-open', 'special', 'Open Shop & Studio', 'Open plan · storage', 120, null, 680]
];

const CATEGORY_LABELS = {
	apartment: 'Apartment',
	courtyard: 'Rural & Courtyard',
	duplex: 'Duplex',
	special: 'Special'
};
const UI_STRINGS = ['All categories', 'Search templates', 'Sort by area', 'Show more', 'Plot'];
const LEGACY_6 = ['studio', 'onebed', 'twobed', 'threebed', 'fourbed', 'duplex'];
const KINDS = new Set(['living', 'bed', 'kitchen', 'bath', 'balcony', 'dining', 'entry',
	'stairs', 'study', 'room', 'yard', 'gate', 'annex', 'corridor']);
const ZONES = new Set(['indoor', 'semi', 'outdoor']);
const MATERIALS = new Set(['glass', 'wood', 'brick', 'lowe', 'concrete']);
const INSET = 7;
const PPM_MIN = 18, PPM_MAX = 160;
const STD_OUTER = [{ x: 40, y: 40, w: 920, h: 600 }];

/* Baseline geometry of the original 6 templates (must remain unchanged per §4). */
const LEGACY_GEOMETRY = {
	studio: {
		outer: STD_OUTER, levels: [],
		rooms: [
			['living', 'living', 40, 40, 600, 420],
			['kitchen', 'kitchen', 640, 40, 320, 210],
			['bath', 'bath', 640, 250, 320, 210],
			['balcony', 'balcony', 40, 460, 600, 180],
			['entry', 'entry', 640, 460, 320, 180]
		]
	},
	onebed: {
		outer: STD_OUTER, levels: [],
		rooms: [
			['living', 'living', 40, 40, 460, 330],
			['bedroom', 'bed', 500, 40, 460, 330],
			['kitchen', 'kitchen', 40, 370, 260, 270],
			['bath', 'bath', 300, 370, 220, 270],
			['balcony', 'balcony', 520, 370, 440, 270]
		]
	},
	twobed: {
		outer: STD_OUTER, levels: [],
		rooms: [
			['living', 'living', 40, 40, 440, 380],
			['master', 'bed', 480, 40, 260, 380],
			['second', 'bed', 740, 40, 220, 380],
			['kitchen', 'kitchen', 40, 420, 260, 220],
			['dining', 'dining', 300, 420, 180, 220],
			['bath', 'bath', 480, 420, 200, 220],
			['balcony', 'balcony', 680, 420, 280, 220]
		]
	},
	threebed: {
		outer: STD_OUTER, levels: [],
		rooms: [
			['master', 'bed', 40, 40, 280, 320],
			['living', 'living', 320, 40, 400, 320],
			['dining', 'dining', 720, 40, 240, 160],
			['kitchen', 'kitchen', 720, 200, 240, 160],
			['second', 'bed', 40, 360, 260, 280],
			['kids', 'bed', 300, 360, 240, 280],
			['bath', 'bath', 540, 360, 180, 280],
			['balcony', 'balcony', 720, 360, 240, 280]
		]
	},
	fourbed: {
		outer: STD_OUTER, levels: [],
		rooms: [
			['master', 'bed', 40, 40, 250, 270],
			['living', 'living', 290, 40, 400, 270],
			['second', 'bed', 690, 40, 270, 270],
			['elder', 'bed', 40, 310, 220, 180],
			['dining', 'dining', 260, 310, 240, 180],
			['kitchen', 'kitchen', 500, 310, 240, 180],
			['bath', 'bath', 740, 310, 220, 180],
			['kids', 'bed', 40, 490, 250, 150],
			['hall', 'entry', 290, 490, 200, 150],
			['bath2', 'bath', 490, 490, 180, 150],
			['balcony', 'balcony', 670, 490, 290, 150]
		]
	},
	duplex: {
		outer: [{ x: 40, y: 80, w: 430, h: 560 }, { x: 530, y: 80, w: 430, h: 560 }],
		levels: [
			{ label: 'Floor 1', x: 255, y: 62 },
			{ label: 'Floor 2', x: 745, y: 62 }
		],
		rooms: [
			['living', 'living', 40, 80, 430, 220],
			['dining', 'dining', 40, 300, 230, 160],
			['kitchen', 'kitchen', 270, 300, 200, 160],
			['bath', 'bath', 40, 460, 170, 180],
			['entry', 'stairs', 210, 460, 260, 180],
			['master', 'bed', 530, 80, 430, 220],
			['second', 'bed', 530, 300, 210, 170],
			['study', 'study', 740, 300, 220, 170],
			['bath2', 'bath', 530, 470, 190, 170],
			['terrace', 'balcony', 720, 470, 240, 170]
		]
	}
};

/* Minimal SVG DOM stub so buildPreviewForId() can be exercised offline. */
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

function loadTemplatesModule() {
	/* loadModule() executes the shipped module with LuCI-style globals. */
	try {
		const mod = loadModule(TPL_PATH);
		if (mod && Array.isArray(mod.TEMPLATES) && Array.isArray(mod.TEMPLATE_CATEGORIES))
			return mod;
	} catch (e) {
		/* Fall through to direct evaluation below. */
	}
	const src = fs.readFileSync(TPL_PATH, 'utf8');
	const body = /\breturn\b/.test(src) ? src : src + '\nreturn { TEMPLATE_CATEGORIES: TEMPLATE_CATEGORIES, TEMPLATES: TEMPLATES };';
	return new Function(body)();
}

function loadFloorplanModule(tplMod) {
	const store = Object.create(null);
	const win = {
		localStorage: {
			getItem: k => (k in store ? store[k] : null),
			setItem: (k, v) => { store[k] = String(v); },
			removeItem: k => { delete store[k]; }
		}
	};
	const doc = {
		createElementNS: (ns, tag) => new El(tag),
		createTextNode: (text) => ({ text: String(text) })
	};
	const src = fs.readFileSync(FP_PATH, 'utf8');
	return new Function(
		'baseclass', '_', 'window', 'document', 'L', 'rpc', 'ui', 'signal_ie',
		'floorplan', 'floorplan_templates', src
	)({ extend: o => o }, s => s, win, doc, {}, {}, {}, undefined, undefined, tplMod);
}

function parsePoString(s) {
	const inner = String(s || '').replace(/^"/, '').replace(/"$/, '');
	return inner.replace(/\\(n|t|r|"|\\)/g, (_, c) =>
		c === 'n' ? '\n' : c === 't' ? '\t' : c === 'r' ? '\r' : c);
}

function parseCatalogue(file) {
	const lines = fs.readFileSync(file, 'utf8').split(/\r?\n/);
	const entries = {}, dups = [];
	let msgid = null, msgstr = null, field = null;
	function flush() {
		if (msgid !== null) {
			if (Object.prototype.hasOwnProperty.call(entries, msgid))
				dups.push(msgid);
			entries[msgid] = msgstr === null ? '' : msgstr;
		}
		msgid = null; msgstr = null;
	}
	for (const raw of lines) {
		const line = raw.trim();
		if (!line || line[0] === '#')
			continue;
		if (line.startsWith('msgid ')) {
			flush(); field = 'id'; msgid = parsePoString(line.slice(6));
		} else if (line.startsWith('msgstr ')) {
			field = 'str'; msgstr = parsePoString(line.slice(7));
		} else if (line.startsWith('msgid_plural ') || line.startsWith('msgstr[')) {
			field = null;
		} else if (line[0] === '"') {
			const piece = parsePoString(line);
			if (field === 'id' && msgid !== null) msgid += piece;
			else if (field === 'str' && msgstr !== null) msgstr += piece;
		} else {
			flush(); field = null;
		}
	}
	flush();
	return { entries, dups };
}

function serializeSvg(node) {
	if (!node || typeof node !== 'object')
		return String(node || '');
	const attrs = Object.keys(node.attrs || {}).map(k => ' ' + k + '="' + node.attrs[k] + '"').join('');
	return '<' + node.tagName + attrs + '>' + (node.children || []).map(serializeSvg).join('') + '</' + node.tagName + '>';
}

function rectOverlap(a, b) {
	const ox = Math.min(a.x + a.w, b.x + b.w) - Math.max(a.x, b.x);
	const oy = Math.min(a.y + a.h, b.y + b.h) - Math.max(a.y, b.y);
	return ox > INSET && oy > INSET;
}

const tplMod = loadTemplatesModule();
const TEMPLATES = tplMod.TEMPLATES;
const CATEGORIES = tplMod.TEMPLATE_CATEGORIES;
const fp = loadFloorplanModule(tplMod);
const byId = {};
TEMPLATES.forEach(t => { byId[t.id] = t; });

test('template module exposes 27 unique templates and 4 categories', () => {
	assert.strictEqual(TEMPLATES.length, 27, 'expected 27 templates');
	assert.strictEqual(CATEGORIES.length, 4, 'expected 4 categories');
	assert.deepStrictEqual(CATEGORIES.map(c => c.id).sort(), Object.keys(CATEGORY_LABELS).sort());
	CATEGORIES.forEach(c => assert.strictEqual(c.label, CATEGORY_LABELS[c.id]));
	const ids = TEMPLATES.map(t => t.id);
	assert.strictEqual(new Set(ids).size, 27, 'template ids must be unique');
	ids.forEach(id => assert.match(id, /^[a-z0-9-]+$/, 'invalid id: ' + id));
	LEGACY_6.forEach(id => assert.ok(byId[id], 'legacy id missing: ' + id));
	assert.strictEqual(byId.studio.category, 'apartment');
	assert.strictEqual(byId.duplex.category, 'duplex');
});

test('legacy 6 templates keep exact baseline geometry, area and labels', () => {
	CONTRACT.slice(0, 6).forEach(([id, cat, name, subtitle, area, plot, height]) => {
		const t = byId[id];
		assert.ok(t, 'missing legacy template ' + id);
		assert.strictEqual(t.category, cat);
		assert.strictEqual(t.name, name);
		assert.strictEqual(t.subtitle, subtitle);
		assert.strictEqual(t.area, area);
		assert.strictEqual(t.width, 1000);
		assert.strictEqual(t.height, height);
		assert.strictEqual(plot, null);
		assert.deepStrictEqual(t.outer, LEGACY_GEOMETRY[id].outer, id + ' outer changed');
		assert.deepStrictEqual(t.levels, LEGACY_GEOMETRY[id].levels, id + ' levels changed');
		assert.deepStrictEqual(
			t.rooms.map(r => [r.id, r.kind, r.x, r.y, r.w, r.h]),
			LEGACY_GEOMETRY[id].rooms, id + ' rooms changed');
	});
});

test('all 27 templates match CONTRACT §4 metadata and area fields', () => {
	CONTRACT.forEach(([id, cat, name, subtitle, area, plot, height]) => {
		const t = byId[id];
		assert.ok(t, 'missing template ' + id);
		assert.strictEqual(t.category, cat, id + ' category');
		assert.strictEqual(t.name, name, id + ' name');
		assert.strictEqual(t.subtitle, subtitle, id + ' subtitle');
		assert.strictEqual(t.area, area, id + ' area');
		assert.strictEqual(t.width, 1000, id + ' width');
		assert.strictEqual(t.height, height, id + ' height');
		assert.ok([680, 820].includes(t.height), id + ' height enum');
		assert.ok(Array.isArray(t.tags) && t.tags.length <= 8, id + ' tags <=8');
		t.tags.forEach(tag => assert.ok(/^[A-Za-z0-9_-]+$/.test(tag), id + ' ASCII tag ' + tag));
		if (plot === null)
			assert.ok(t.plotArea === undefined || t.plotArea === null, id + ' unexpected plotArea');
		else
			assert.strictEqual(t.plotArea, plot, id + ' plotArea');
		if (t.builtArea !== undefined)
			assert.ok(t.builtArea > 0, id + ' builtArea');
		if (t.plotArea !== undefined && t.plotArea !== null) {
			assert.ok(t.plotArea >= t.area, id + ' plotArea >= area');
			if (t.builtArea !== undefined)
				assert.ok(t.builtArea <= t.plotArea, id + ' builtArea <= plotArea');
		}
	});
});

test('outer/levels correspondence, canvas bounds and ppm for all 27 templates', () => {
	TEMPLATES.forEach(t => {
		const id = t.id;
		assert.ok(Array.isArray(t.outer) && t.outer.length > 0, id + ' outer');
		assert.ok(Array.isArray(t.levels), id + ' levels');
		if (t.levels.length)
			assert.strictEqual(t.levels.length, t.outer.length, id + ' levels/outer mismatch');
		let outerArea = 0;
		t.outer.forEach(o => {
			assert.ok(o.w > 0 && o.h > 0, id + ' outer size');
			assert.ok(o.x >= 0 && o.y >= 0 && o.x + o.w <= t.width && o.y + o.h <= t.height, id + ' outer bounds');
			outerArea += o.w * o.h;
		});
		for (let i = 0; i < t.outer.length; i++) {
			for (let j = i + 1; j < t.outer.length; j++)
				assert.ok(!rectOverlap(t.outer[i], t.outer[j]), id + ' overlapping outer rects');
		}
		const ppm = Math.sqrt(outerArea / t.area);
		assert.ok(ppm >= PPM_MIN && ppm <= PPM_MAX, id + ' ppm=' + ppm + ' outside 18-160');
		const bbox = t.rooms.reduce((b, r) => ({
			minX: Math.min(b.minX, r.x), maxX: Math.max(b.maxX, r.x + r.w),
			minY: Math.min(b.minY, r.y), maxY: Math.max(b.maxY, r.y + r.h)
		}), { minX: Infinity, maxX: -Infinity, minY: Infinity, maxY: -Infinity });
		if (!LEGACY_6.includes(id))
			assert.ok((bbox.maxX - bbox.minX) / t.width >= 0.85 &&
				(bbox.maxY - bbox.minY) / t.height >= 0.85,
				id + ' rooms bbox must fill >=85% of canvas width/height');
		t.rooms.forEach(r => {
			const lim = (r.zone === 'outdoor' || r.kind === 'yard' || r.kind === 'corridor') ? 40 : 12;
			const mw = r.w / ppm, mh = r.h / ppm;
			assert.ok(mw >= 1 && mh >= 1 && mw <= lim && mh <= lim,
				id + '/' + r.id + ' metre size ' + mw.toFixed(1) + 'x' + mh.toFixed(1) + ' outside 1..' + lim);
		});
	});
});

test('room bounds, min size, non-overlap, unique ids, kind and zone enums', () => {
	TEMPLATES.forEach(t => {
		const id = t.id;
		assert.ok(Array.isArray(t.rooms) && t.rooms.length > 0, id + ' rooms');
		const seen = new Set();
		t.rooms.forEach(r => {
			assert.ok(!seen.has(r.id), id + ' duplicate room.id ' + r.id);
			seen.add(r.id);
			assert.ok(r.w >= 40 && r.h >= 40, id + '/' + r.id + ' too small');
			assert.ok(r.x >= 0 && r.y >= 0 && r.x + r.w <= t.width && r.y + r.h <= t.height,
				id + '/' + r.id + ' outside canvas');
			assert.ok(KINDS.has(r.kind || 'room'), id + '/' + r.id + ' unsupported kind ' + r.kind);
			const zone = r.zone || 'indoor';
			assert.ok(ZONES.has(zone), id + '/' + r.id + ' invalid zone ' + zone);
			if (r.wallMaterial !== undefined)
				assert.ok(MATERIALS.has(r.wallMaterial), id + '/' + r.id + ' invalid wallMaterial');
		});
		for (let i = 0; i < t.rooms.length; i++) {
			for (let j = i + 1; j < t.rooms.length; j++)
				assert.ok(!rectOverlap(t.rooms[i], t.rooms[j]),
					id + ' rooms overlap: ' + t.rooms[i].id + ' / ' + t.rooms[j].id);
		}
	});
});

test('floorplan.js exposes catalogue API and renders all 27 previews safely', () => {
	assert.strictEqual(typeof fp.listTemplates, 'function');
	assert.strictEqual(typeof fp.listTemplateCategories, 'function');
	assert.strictEqual(typeof fp.getTemplate, 'function');
	assert.strictEqual(typeof fp.buildPreviewForId, 'function');
	assert.strictEqual(fp.listTemplates().length, 27);
	assert.strictEqual(fp.listTemplateCategories().length, 4);
	TEMPLATES.forEach(t => assert.strictEqual(fp.getTemplate(t.id), t));
	TEMPLATES.forEach(t => {
		const svg = serializeSvg(fp.buildPreviewForId(t.id));
		assert.ok(svg.startsWith('<svg') && svg.includes('viewBox="0 0 ' + t.width + ' ' + t.height + '"'),
			t.id + ' preview svg');
		assert.ok(!/<script|onload=|href="https?:/i.test(svg), t.id + ' unsafe preview svg');
	});
});

test('floorplan.js renders new yard/gate/annex/corridor kinds and zone', () => {
	const src = fs.readFileSync(FP_PATH, 'utf8');
	['yard', 'gate', 'annex', 'corridor'].forEach(kind => {
		assert.ok(new RegExp("['\"]" + kind + "['\"]").test(src),
			'floorplan.js missing rendering branch for kind ' + kind);
	});
	['indoor', 'semi', 'outdoor'].forEach(zone => {
		assert.ok(new RegExp("['\"]" + zone + "['\"]").test(src),
			'floorplan.js missing zone handling for ' + zone);
	});
	assert.ok(src.includes('listTemplateCategories'), 'listTemplateCategories export missing');
});

test('overview.js has category tabs, search, sort, optgroup and lazy rendering', () => {
	const src = fs.readFileSync(OVERVIEW_PATH, 'utf8');
	[
		'listTemplateCategories', 'data-category', 'All categories', 'Search templates',
		'Sort by area', 'Show more', 'optgroup', 'PAGE_SIZE', 'filterState',
		'renderCards', 'matchesFilter', 'buildPreviewForId'
	].forEach(sym => assert.ok(src.includes(sym), 'overview.js missing ' + sym));
});

test('PO/POT cover 4 category labels, 5 UI strings and template translations', () => {
	const po = parseCatalogue(PO_PATH);
	const pot = parseCatalogue(POT_PATH);
	assert.deepStrictEqual(po.dups, [], 'duplicate msgids in PO');
	assert.deepStrictEqual(pot.dups, [], 'duplicate msgids in POT');
	const required = Object.values(CATEGORY_LABELS).concat(UI_STRINGS);
	CONTRACT.forEach(([, , name, subtitle]) => required.push(name, subtitle));
	required.forEach(key => {
		assert.ok(Object.prototype.hasOwnProperty.call(po.entries, key), 'PO missing msgid ' + key);
		assert.ok(/[\u3400-\u9fff]/.test(po.entries[key]), 'PO msgstr not Chinese for ' + key);
		assert.ok(Object.prototype.hasOwnProperty.call(pot.entries, key), 'POT missing msgid ' + key);
		assert.strictEqual(pot.entries[key], '', 'POT msgstr should be empty for ' + key);
	});
});

console.log('Floorplan templates suite: ' + passed + ' passed, ' + failed + ' failed');
process.exit(failed ? 1 : 0);
