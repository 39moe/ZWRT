// SPDX-License-Identifier: GPL-2.0-only
'use strict';
'require baseclass';

/*
 * Floor plan support for the ZMesh topology view.
 *
 * All built-in templates are original schematic drawings defined below as
 * plain room rectangles and rendered from scratch at runtime (walls, doors,
 * windows, schematic furniture).  No third-party drawings, photos, map data
 * or fonts are bundled or fetched, so the built-in plans are covered by this
 * package's GPL-2.0-only licence and carry no external copyright obligations.
 *
 * Custom plans are chosen by the user from a local file and are stored only
 * in this browser's localStorage (never uploaded to the router).  Room edits
 * (names, dimensions, areas, added rooms) are likewise kept in localStorage
 * per floor plan.
 */

var MODE_KEY = 'zmesh.topo.layout.v1';
var PLAN_KEY = 'zmesh.fp.plan.v1';
var POS_KEY = 'zmesh.fp.pos.v2';
var CUSTOM_KEY = 'zmesh.fp.custom.v1';
var EDIT_KEY = 'zmesh.fp.edit.v1';
var DEFAULT_TEMPLATE_ID = 'twobed';
var PLAN_CANVAS_W = 1000;
var CUSTOM_PLAN_MIN_H = 420;
var CUSTOM_PLAN_MAX_H = 1320;
var MAX_CUSTOM_DATA_LEN = 2600000;
var ROOM_MIN_M = 0.8;
var ROOM_MAX_M = 40;
var ROOM_MIN_AREA = ROOM_MIN_M * ROOM_MIN_M;
var ROOM_MAX_AREA = ROOM_MAX_M * ROOM_MAX_M;
var LAYOUT_MAX_PPM = 160;

var TEMPLATES = [
	{
		id: 'studio',
		name: 'Studio',
		subtitle: 'Open-plan · 1 room',
		area: 38,
		width: 1000,
		height: 680,
		outer: [ { x: 40, y: 40, w: 920, h: 600 } ],
		levels: [],
		rooms: [
			{ id: 'living', name: 'Living & Sleeping', kind: 'living', x: 40, y: 40, w: 600, h: 420 },
			{ id: 'kitchen', name: 'Kitchen', kind: 'kitchen', x: 640, y: 40, w: 320, h: 210 },
			{ id: 'bath', name: 'Bathroom', kind: 'bath', x: 640, y: 250, w: 320, h: 210 },
			{ id: 'balcony', name: 'Balcony', kind: 'balcony', x: 40, y: 460, w: 600, h: 180 },
			{ id: 'entry', name: 'Entry', kind: 'entry', x: 640, y: 460, w: 320, h: 180 }
		]
	},
	{
		id: 'onebed',
		name: '1-Bedroom',
		subtitle: '1 bedroom · 1 living room',
		area: 56,
		width: 1000,
		height: 680,
		outer: [ { x: 40, y: 40, w: 920, h: 600 } ],
		levels: [],
		rooms: [
			{ id: 'living', name: 'Living Room', kind: 'living', x: 40, y: 40, w: 460, h: 330 },
			{ id: 'bedroom', name: 'Bedroom', kind: 'bed', x: 500, y: 40, w: 460, h: 330 },
			{ id: 'kitchen', name: 'Kitchen', kind: 'kitchen', x: 40, y: 370, w: 260, h: 270 },
			{ id: 'bath', name: 'Bathroom', kind: 'bath', x: 300, y: 370, w: 220, h: 270 },
			{ id: 'balcony', name: 'Balcony', kind: 'balcony', x: 520, y: 370, w: 440, h: 270 }
		]
	},
	{
		id: 'twobed',
		name: '2-Bedroom',
		subtitle: '2 bedrooms · 1 living room',
		area: 82,
		width: 1000,
		height: 680,
		outer: [ { x: 40, y: 40, w: 920, h: 600 } ],
		levels: [],
		rooms: [
			{ id: 'living', name: 'Living Room', kind: 'living', x: 40, y: 40, w: 440, h: 380 },
			{ id: 'master', name: 'Master Bedroom', kind: 'bed', x: 480, y: 40, w: 260, h: 380 },
			{ id: 'second', name: 'Second Bedroom', kind: 'bed', x: 740, y: 40, w: 220, h: 380 },
			{ id: 'kitchen', name: 'Kitchen', kind: 'kitchen', x: 40, y: 420, w: 260, h: 220 },
			{ id: 'dining', name: 'Dining', kind: 'dining', x: 300, y: 420, w: 180, h: 220 },
			{ id: 'bath', name: 'Bathroom', kind: 'bath', x: 480, y: 420, w: 200, h: 220 },
			{ id: 'balcony', name: 'Balcony', kind: 'balcony', x: 680, y: 420, w: 280, h: 220 }
		]
	},
	{
		id: 'threebed',
		name: '3-Bedroom',
		subtitle: '3 bedrooms · 2 halls',
		area: 112,
		width: 1000,
		height: 680,
		outer: [ { x: 40, y: 40, w: 920, h: 600 } ],
		levels: [],
		rooms: [
			{ id: 'master', name: 'Master Bedroom', kind: 'bed', x: 40, y: 40, w: 280, h: 320 },
			{ id: 'living', name: 'Living Room', kind: 'living', x: 320, y: 40, w: 400, h: 320 },
			{ id: 'dining', name: 'Dining', kind: 'dining', x: 720, y: 40, w: 240, h: 160 },
			{ id: 'kitchen', name: 'Kitchen', kind: 'kitchen', x: 720, y: 200, w: 240, h: 160 },
			{ id: 'second', name: 'Second Bedroom', kind: 'bed', x: 40, y: 360, w: 260, h: 280 },
			{ id: 'kids', name: 'Kids Room', kind: 'bed', x: 300, y: 360, w: 240, h: 280 },
			{ id: 'bath', name: 'Bathroom', kind: 'bath', x: 540, y: 360, w: 180, h: 280 },
			{ id: 'balcony', name: 'Balcony', kind: 'balcony', x: 720, y: 360, w: 240, h: 280 }
		]
	},
	{
		id: 'fourbed',
		name: '4-Bedroom',
		subtitle: '4 bedrooms · 2 halls · 2 baths',
		area: 136,
		width: 1000,
		height: 680,
		outer: [ { x: 40, y: 40, w: 920, h: 600 } ],
		levels: [],
		rooms: [
			{ id: 'master', name: 'Master Bedroom', kind: 'bed', x: 40, y: 40, w: 250, h: 270 },
			{ id: 'living', name: 'Living Room', kind: 'living', x: 290, y: 40, w: 400, h: 270 },
			{ id: 'second', name: 'Second Bedroom', kind: 'bed', x: 690, y: 40, w: 270, h: 270 },
			{ id: 'elder', name: 'Guest Bedroom', kind: 'bed', x: 40, y: 310, w: 220, h: 180 },
			{ id: 'dining', name: 'Dining', kind: 'dining', x: 260, y: 310, w: 240, h: 180 },
			{ id: 'kitchen', name: 'Kitchen', kind: 'kitchen', x: 500, y: 310, w: 240, h: 180 },
			{ id: 'bath', name: 'Shared Bath', kind: 'bath', x: 740, y: 310, w: 220, h: 180 },
			{ id: 'kids', name: 'Kids Room', kind: 'bed', x: 40, y: 490, w: 250, h: 150 },
			{ id: 'hall', name: 'Hallway', kind: 'entry', x: 290, y: 490, w: 200, h: 150 },
			{ id: 'bath2', name: 'Master Bath', kind: 'bath', x: 490, y: 490, w: 180, h: 150 },
			{ id: 'balcony', name: 'Balcony', kind: 'balcony', x: 670, y: 490, w: 290, h: 150 }
		]
	},
	{
		id: 'duplex',
		name: 'Duplex',
		subtitle: 'Two floors · living + 3 rooms',
		area: 148,
		width: 1000,
		height: 680,
		outer: [
			{ x: 40, y: 80, w: 430, h: 560 },
			{ x: 530, y: 80, w: 430, h: 560 }
		],
		levels: [
			{ label: 'Floor 1', x: 255, y: 62 },
			{ label: 'Floor 2', x: 745, y: 62 }
		],
		rooms: [
			{ id: 'living', name: 'Living Room', kind: 'living', x: 40, y: 80, w: 430, h: 220 },
			{ id: 'dining', name: 'Dining', kind: 'dining', x: 40, y: 300, w: 230, h: 160 },
			{ id: 'kitchen', name: 'Kitchen', kind: 'kitchen', x: 270, y: 300, w: 200, h: 160 },
			{ id: 'bath', name: 'Guest Bath', kind: 'bath', x: 40, y: 460, w: 170, h: 180 },
			{ id: 'entry', name: 'Stairs & Entry', kind: 'stairs', x: 210, y: 460, w: 260, h: 180 },
			{ id: 'master', name: 'Master Bedroom', kind: 'bed', x: 530, y: 80, w: 430, h: 220 },
			{ id: 'second', name: 'Second Bedroom', kind: 'bed', x: 530, y: 300, w: 210, h: 170 },
			{ id: 'study', name: 'Study', kind: 'study', x: 740, y: 300, w: 220, h: 170 },
			{ id: 'bath2', name: 'Master Bath', kind: 'bath', x: 530, y: 470, w: 190, h: 170 },
			{ id: 'terrace', name: 'Terrace', kind: 'balcony', x: 720, y: 470, w: 240, h: 170 }
		]
	}
];

/* In-memory mirror backed by router-side /etc/zmesh/topology_ui.json (no localStorage). */
var MEM_STORE = {};
var PENDING_SET = {};
var PENDING_DEL = {};
var FLUSH_SCHEDULED = false;
var SAVING_COUNT = 0;
var PERSIST_FN = null;

function setPersistHandler(fn) {
	PERSIST_FN = (typeof fn === 'function') ? fn : null;
}

function hasPendingPersist() {
	return SAVING_COUNT > 0 || Object.keys(PENDING_SET).length > 0 || Object.keys(PENDING_DEL).length > 0;
}

function hydrateStore(obj) {
	if (!obj || typeof obj !== 'object' || Array.isArray(obj))
		return;
	var next = {};
	Object.keys(obj).forEach(function(k) {
		if (typeof obj[k] === 'string')
			next[k] = obj[k];
	});
	MEM_STORE = next;
}

function flushPersist() {
	FLUSH_SCHEDULED = false;
	if (!PERSIST_FN)
		return;
	var setKeys = Object.keys(PENDING_SET);
	var delKeys = Object.keys(PENDING_DEL);
	if (!setKeys.length && !delKeys.length)
		return;
	var patch = { set: {}, remove: [] };
	setKeys.forEach(function(k) {
		patch.set[k] = PENDING_SET[k];
		delete PENDING_SET[k];
	});
	delKeys.forEach(function(k) {
		patch.remove.push(k);
		delete PENDING_DEL[k];
	});
	SAVING_COUNT++;
	Promise.resolve().then(function() {
		return PERSIST_FN(patch);
	}).then(function() {
		SAVING_COUNT = Math.max(0, SAVING_COUNT - 1);
		if (Object.keys(PENDING_SET).length || Object.keys(PENDING_DEL).length)
			scheduleFlush();
	}, function() {
		SAVING_COUNT = Math.max(0, SAVING_COUNT - 1);
		if (Object.keys(PENDING_SET).length || Object.keys(PENDING_DEL).length)
			scheduleFlush();
	});
}

function scheduleFlush() {
	if (FLUSH_SCHEDULED || !PERSIST_FN)
		return;
	FLUSH_SCHEDULED = true;
	Promise.resolve().then(flushPersist);
}

/* Only these non-credential UI keys may enter localStorage or be synced to
 * /etc/zmesh/topology_ui.json. Mirrors the rpcd save_topology_store whitelist. */
var ALLOWED_STORE_KEYS = {
	'zmesh.topo.layout.v1': true,
	'zmesh.topo.style.v1': true,
	'zmesh.topo.pos.v1.modern': true,
	'zmesh.topo.pos.v1.classic': true,
	'zmesh.fp.plan.v1': true,
	'zmesh.fp.pos.v2': true,
	'zmesh.fp.edit.v1': true,
	'zmesh.fp.custom.v1': true,
	'zmesh.fp.expanded.v1': true,
	'zmesh.fp.groups.v1': true,
	'zmesh.fp.coverage.v1': true
};

function storeGet(key) {
	return Object.prototype.hasOwnProperty.call(MEM_STORE, key) ? MEM_STORE[key] : null;
}

function storeSet(key, val) {
	if (!ALLOWED_STORE_KEYS[key] || typeof val !== 'string')
		return false;
	var s = String(val);
	MEM_STORE[key] = s;
	delete PENDING_DEL[key];
	PENDING_SET[key] = s;
	scheduleFlush();
	return true;
}

function storeRemove(key) {
	if (!ALLOWED_STORE_KEYS[key])
		return;
	delete MEM_STORE[key];
	delete PENDING_SET[key];
	PENDING_DEL[key] = true;
	scheduleFlush();
}

function round1(v) {
	return Math.round(v * 10) / 10;
}

function round2(v) {
	return Math.round(v * 100) / 100;
}

function clampNum(v, lo, hi) {
	return Math.min(hi, Math.max(lo, v));
}

function listTemplates() {
	return TEMPLATES.slice();
}

function findTemplate(id) {
	for (var i = 0; i < TEMPLATES.length; i++) {
		if (TEMPLATES[i].id === id)
			return TEMPLATES[i];
	}
	return null;
}

function getTemplate(id) {
	return findTemplate(id);
}

function getLayoutMode() {
	return storeGet(MODE_KEY) === 'floorplan' ? 'floorplan' : 'topology';
}

function setLayoutMode(mode) {
	storeSet(MODE_KEY, mode === 'floorplan' ? 'floorplan' : 'topology');
}

function getPlanId() {
	var id = storeGet(PLAN_KEY) || DEFAULT_TEMPLATE_ID;
	if (id === 'custom') {
		var c = getCustomPlan();
		return c ? 'custom' : DEFAULT_TEMPLATE_ID;
	}
	return findTemplate(id) ? id : DEFAULT_TEMPLATE_ID;
}

function setPlanId(id) {
	if (id === 'custom') {
		if (getCustomPlan())
			storeSet(PLAN_KEY, 'custom');
		else
			storeSet(PLAN_KEY, DEFAULT_TEMPLATE_ID);
		return;
	}
	storeSet(PLAN_KEY, findTemplate(id) ? id : DEFAULT_TEMPLATE_ID);
}

function sanitizeDataUrl(url) {
	var s = String(url || '');
	if (/^data:image\/(png|jpe?g|webp|gif);base64,[A-Za-z0-9+/=\s]+$/i.test(s))
		return s;
	return '';
}

function getCustomPlan() {
	var raw = storeGet(CUSTOM_KEY);
	if (!raw)
		return null;
	try {
		var obj = JSON.parse(raw);
		if (!obj || typeof obj !== 'object')
			return null;
		var dataUrl = sanitizeDataUrl(obj.dataUrl);
		if (!dataUrl)
			return null;
		var aspect = Number(obj.aspect);
		if (!isFinite(aspect) || aspect <= 0)
			aspect = 720 / 1000;
		var h = Math.round(PLAN_CANVAS_W * aspect);
		if (h < CUSTOM_PLAN_MIN_H)
			h = CUSTOM_PLAN_MIN_H;
		if (h > CUSTOM_PLAN_MAX_H)
			h = CUSTOM_PLAN_MAX_H;
		return {
			id: 'custom',
			kind: 'custom',
			name: String(obj.name || 'Custom Floor Plan').slice(0, 80),
			dataUrl: dataUrl,
			width: PLAN_CANVAS_W,
			height: h,
			aspect: aspect,
			outer: [],
			levels: [],
			rooms: []
		};
	} catch (e) {
		return null;
	}
}

function saveCustomPlan(dataUrl, name, imgW, imgH) {
	var clean = sanitizeDataUrl(dataUrl);
	if (!clean)
		throw new Error(_('The selected file is not a supported image.'));
	var aspect = (Number(imgW) > 0 && Number(imgH) > 0) ? Number(imgH) / Number(imgW) : (720 / 1000);
	var payload = JSON.stringify({ dataUrl: clean, name: String(name || 'Custom Floor Plan').slice(0, 80), aspect: aspect });
	if (payload.length > 650000)
		throw new Error(_('Could not save the floor plan: image is too large for router storage. Try a smaller image.'));
	storeSet(CUSTOM_KEY, payload);
	storeSet(PLAN_KEY, 'custom');
	clearDevicePositions('custom');
	resetPlanEdits('custom');
	return getCustomPlan();
}

function clearCustomPlan() {
	storeRemove(CUSTOM_KEY);
	if (storeGet(PLAN_KEY) === 'custom')
		storeSet(PLAN_KEY, DEFAULT_TEMPLATE_ID);
	clearDevicePositions('custom');
	resetPlanEdits('custom');
}

function loadAllPositions() {
	var raw = storeGet(POS_KEY);
	if (!raw)
		return {};
	try {
		var obj = JSON.parse(raw);
		if (!obj || typeof obj !== 'object' || Array.isArray(obj))
			return {};
		return obj;
	} catch (e) {
		return {};
	}
}

function sanitizePositionMap(map) {
	var out = {};
	if (!map || typeof map !== 'object' || Array.isArray(map))
		return out;
	Object.keys(map).forEach(function(k) {
		var p = map[k];
		if (p && isFinite(Number(p.x)) && isFinite(Number(p.y))) {
			var x = Number(p.x), y = Number(p.y);
			if (x >= 0 && x <= 1 && y >= 0 && y <= 1)
				out[k] = { x: x, y: y };
		}
	});
	return out;
}

function getDevicePositions(planId) {
	var all = loadAllPositions();
	var pid = String(planId || getPlanId());
	return sanitizePositionMap(all[pid]);
}

function saveDevicePositions(map, planId) {
	var all = loadAllPositions();
	var pid = String(planId || getPlanId());
	all[pid] = sanitizePositionMap(map);
	storeSet(POS_KEY, JSON.stringify(all));
}

function clearDevicePositions(planId) {
	var all = loadAllPositions();
	var pid = String(planId || getPlanId());
	delete all[pid];
	storeSet(POS_KEY, JSON.stringify(all));
}

/* ---- Image import (custom floor plan) -------------------------------- */

function readFileAsDataUrl(file) {
	return new Promise(function(resolve, reject) {
		var reader = new FileReader();
		reader.onerror = function() { reject(new Error(_('Unable to read the selected image.'))); };
		reader.onload = function() { resolve(String(reader.result || '')); };
		reader.readAsDataURL(file);
	});
}

function loadImage(src) {
	return new Promise(function(resolve, reject) {
		var img = new Image();
		img.onload = function() { resolve(img); };
		img.onerror = function() { reject(new Error(_('Unable to decode the selected image.'))); };
		img.src = src;
	});
}

function importImageFile(file, maxDim) {
	return Promise.resolve().then(function() {
		if (!file)
			throw new Error(_('No image file selected.'));
		if (!/^image\//.test(String(file.type || '')))
			throw new Error(_('Please choose an image file (PNG, JPEG or WebP).'));
		if (Number(file.size || 0) > 15 * 1024 * 1024)
			throw new Error(_('Image is too large (max 15 MB).'));
		return readFileAsDataUrl(file);
	}).then(function(dataUrl) {
		return loadImage(dataUrl);
	}).then(function(img) {
		var w = Number(img.naturalWidth || img.width || 0);
		var h = Number(img.naturalHeight || img.height || 0);
		if (!(w > 0 && h > 0))
			throw new Error(_('The selected image has no usable dimensions.'));
		var dim = Math.max(w, h);
		var limit = Number(maxDim) > 0 ? Number(maxDim) : 1600;
		if (dim > limit)
			dim = limit;
		var q = 0.86;
		var url = '';
		for (var attempt = 0; attempt < 6; attempt++) {
			var scale = dim / Math.max(w, h);
			var cw = Math.max(1, Math.round(w * scale));
			var ch = Math.max(1, Math.round(h * scale));
			var canvas = document.createElement('canvas');
			canvas.width = cw;
			canvas.height = ch;
			var ctx = canvas.getContext('2d');
			if (!ctx)
				throw new Error(_('Canvas rendering is not available in this browser.'));
			ctx.fillStyle = '#ffffff';
			ctx.fillRect(0, 0, cw, ch);
			ctx.drawImage(img, 0, 0, cw, ch);
			url = canvas.toDataURL('image/jpeg', q);
			if (url.length <= 2200000)
				break;
			dim = Math.max(640, Math.round(dim * 0.78));
			q = Math.max(0.5, q - 0.08);
		}
		if (!url || url.length > MAX_CUSTOM_DATA_LEN)
			throw new Error(_('Image is still too large after compression. Please use a simpler or smaller floor plan image.'));
		var aspect = h / w;
		return {
			dataUrl: url,
			name: String(file.name || 'Custom Floor Plan').replace(/\.[^.]+$/, '').slice(0, 60) || 'Custom Floor Plan',
			width: w,
			height: h,
			aspect: aspect
		};
	});
}

/* ---- Editable room model (metres) and layout ------------------------- */

function totalOuterArea(tpl) {
	var a = 0;
	(tpl.outer || []).forEach(function(o) { a += o.w * o.h; });
	return a > 0 ? a : 1;
}

function templatePpm(tpl) {
	var outer = totalOuterArea(tpl);
	return Math.sqrt(outer / Math.max(1, tpl.area));
}

function loadEdits() {
	var raw = storeGet(EDIT_KEY);
	if (!raw)
		return {};
	try {
		var obj = JSON.parse(raw);
		return (obj && typeof obj === 'object' && !Array.isArray(obj)) ? obj : {};
	} catch (e) {
		return {};
	}
}

function getPlanOverride(planId) {
	var all = loadEdits();
	var entry = all[String(planId)];
	if (entry && Array.isArray(entry.rooms) && entry.rooms.length)
		return entry;
	return null;
}

function hasPlanEdits(planId) {
	return !!getPlanOverride(planId);
}

function resetPlanEdits(planId) {
	var all = loadEdits();
	var pid = String(planId || getPlanId());
	if (Object.prototype.hasOwnProperty.call(all, pid)) {
		delete all[pid];
		storeSet(EDIT_KEY, JSON.stringify(all));
	}
}

/* Keep built-in room names as translatable source keys so switching the
 * interface language never leaves translated names frozen in localStorage.
 * Only names typed by the user are stored explicitly. */
function parseDefaultRoomName(s) {
	var m = /^(.*?)\s+(\d+)$/.exec(s);
	if (!m)
		return null;
	var known = [ 'New Room', 'Room' ];
	for (var i = 0; i < known.length; i++) {
		if (m[1] === known[i] || _(known[i]) === m[1])
			return { name: known[i], nameNum: m[2], explicit: false };
	}
	return null;
}

function canonicalRoomName(name) {
	var s = String(name == null ? '' : name).trim();
	if (!s)
		return { name: '', explicit: false };
	var def = parseDefaultRoomName(s);
	if (def)
		return def;
	for (var i = 0; i < TEMPLATES.length; i++) {
		var rooms = TEMPLATES[i].rooms || [];
		for (var j = 0; j < rooms.length; j++) {
			if (rooms[j].name === s || _(rooms[j].name) === s)
				return { name: rooms[j].name, explicit: false };
		}
	}
	return { name: s, explicit: true };
}

function normalizeRoom(r, idx) {
	var out = {};
	var mw = Number(r && r.mw), mh = Number(r && r.mh);
	var mx = Number(r && r.mx), my = Number(r && r.my);
	var canon = (r && r.nameNum && (r.name === 'New Room' || r.name === 'Room')) ?
		{ name: r.name, nameNum: String(r.nameNum), explicit: false } :
		canonicalRoomName(r && r.name);
	var cleanText = function(v, max) {
		return String(v == null ? '' : v)
			.replace(/[\u0000-\u001f\u007f\u200b-\u200f\u202a-\u202e\u2066-\u2069\ufeff]/g, '')
			.trim()
			.slice(0, max);
	};
	var rid = cleanText(r && r.id, 48);
	out.id = /^[A-Za-z0-9_.:-]+$/.test(rid) ? rid : ('room-' + idx + '-' + Date.now());
	out.name = cleanText(canon.name, 40);
	out.nameNum = cleanText(canon.nameNum, 16);
	out.kind = cleanText((r && r.kind) || 'room', 24).replace(/[^A-Za-z0-9_.:-]/g, '') || 'room';
	out.mw = clampNum(isFinite(mw) ? mw : 3, ROOM_MIN_M, ROOM_MAX_M);
	out.mh = clampNum(isFinite(mh) ? mh : 2.8, ROOM_MIN_M, ROOM_MAX_M);
	out.mx = isFinite(mx) ? mx : 0;
	out.my = isFinite(my) ? my : 0;
	out.explicit = canon.explicit;
	return out;
}

function roomsOverlap(a, b) {
	var eps = 0.004;
	return a.mx < b.mx + b.mw - eps && a.mx + a.mw > b.mx + eps &&
	       a.my < b.my + b.mh - eps && a.my + a.mh > b.my + eps;
}

function anyRoomOverlap(list) {
	for (var i = 0; i < list.length; i++) {
		for (var j = i + 1; j < list.length; j++) {
			if (roomsOverlap(list[i], list[j]))
				return true;
		}
	}
	return false;
}

function shelfPackRooms(rooms, aspect) {
	var list = rooms.map(function(r) { return Object.assign({}, r); });
	if (!list.length)
		return list;
	var totalArea = list.reduce(function(s, r) { return s + r.mw * r.mh; }, 0);
	var targetAspect = Number(aspect) > 0.2 ? Number(aspect) : (PLAN_CANVAS_W / 680);
	var targetW = Math.sqrt(Math.max(totalArea, 1) * targetAspect);
	var rows = [], cur = [], curW = 0;
	list.forEach(function(r) {
		if (cur.length && curW + r.mw > targetW * 1.06) {
			rows.push(cur);
			cur = [];
			curW = 0;
		}
		cur.push(r);
		curW += r.mw;
	});
	if (cur.length)
		rows.push(cur);
	var y = 0, maxRowW = 0;
	rows.forEach(function(row) {
		var rowW = 0, rowH = 0;
		row.forEach(function(r) {
			rowW += r.mw;
			if (r.mh > rowH)
				rowH = r.mh;
		});
		if (rowW > maxRowW)
			maxRowW = rowW;
		var x = 0;
		row.forEach(function(r) {
			r.mx = x;
			r.my = y + (rowH - r.mh) / 2;
			x += r.mw;
		});
		y += rowH;
	});
	rows.forEach(function(row) {
		var rowW = 0;
		row.forEach(function(r) { rowW += r.mw; });
		var off = (maxRowW - rowW) / 2;
		if (off > 0)
			row.forEach(function(r) { r.mx += off; });
	});
	return list;
}

function resolveRoomOverlaps(rooms, pinnedId) {
	var list = rooms.map(function(r) { return Object.assign({}, r); });
	if (list.length < 2)
		return list;
	for (var iter = 0; iter < 160; iter++) {
		var moved = false;
		for (var i = 0; i < list.length && !moved; i++) {
			for (var j = i + 1; j < list.length && !moved; j++) {
				var a = list[i], b = list[j];
				if (!roomsOverlap(a, b))
					continue;
				var mover, other;
				if (b.id === pinnedId) {
					mover = a;
					other = b;
				} else if (a.id === pinnedId) {
					mover = b;
					other = a;
				} else {
					mover = b;
					other = a;
				}
				var cands = [
					{ mx: other.mx + other.mw, my: mover.my, d: Math.abs(other.mx + other.mw - mover.mx) },
					{ mx: other.mx - mover.mw, my: mover.my, d: Math.abs(other.mx - mover.mw - mover.mx) },
					{ mx: mover.mx, my: other.my + other.mh, d: Math.abs(other.my + other.mh - mover.my) },
					{ mx: mover.mx, my: other.my - mover.mh, d: Math.abs(other.my - mover.mh - mover.my) }
				];
				cands.sort(function(p, q) { return p.d - q.d; });
				mover.mx = cands[0].mx;
				mover.my = cands[0].my;
				moved = true;
			}
		}
		if (!moved)
			return list;
	}
	if (anyRoomOverlap(list))
		return shelfPackRooms(list);
	return list;
}

function getEditableRooms(planId) {
	var id = String(planId || getPlanId());
	if (id === 'custom') {
		if (!getCustomPlan())
			return [];
		var ovc = getPlanOverride('custom');
		return ovc ? ovc.rooms.map(normalizeRoom) : [];
	}
	var ov = getPlanOverride(id);
	if (ov)
		return ov.rooms.map(normalizeRoom);
	var tpl = findTemplate(id) || findTemplate(DEFAULT_TEMPLATE_ID) || TEMPLATES[0];
	var ppm = templatePpm(tpl);
	return tpl.rooms.map(function(rm) {
		return {
			id: rm.id,
			name: rm.name,
			nameNum: '',
			kind: rm.kind || 'room',
			mw: round2(rm.w / ppm),
			mh: round2(rm.h / ppm),
			mx: round2(rm.x / ppm),
			my: round2(rm.y / ppm),
			explicit: false
		};
	});
}

function saveEditableRooms(planId, rooms, pinnedId, opts) {
	var pid = String(planId || getPlanId());
	if (!Array.isArray(rooms))
		rooms = [];
	if (!rooms.length) {
		resetPlanEdits(pid);
		return { ok: true, rooms: [] };
	}
	var seen = {};
	var clean = rooms.map(function(r, idx) {
		var out = normalizeRoom(r, idx);
		if (!out.name) {
			out.name = 'Room';
			out.nameNum = String(idx + 1);
			out.explicit = false;
		}
		out.mw = round2(out.mw);
		out.mh = round2(out.mh);
		out.mx = round2(out.mx);
		out.my = round2(out.my);
		while (seen[out.id])
			out.id = out.id + '_' + (idx + 1);
		seen[out.id] = true;
		return out;
	});
	clean = resolveRoomOverlaps(clean, pinnedId || clean[clean.length - 1].id);
	clean.forEach(function(r) {
		r.mx = round2(r.mx);
		r.my = round2(r.my);
	});
	var oldPlan = buildPlanById(pid);
	var base = getBasePlan(pid);
	var newPx = layoutRoomsPx(clean, base.width, base.height, base.kind === 'custom' ? 24 : 34);
	var savedPos = getDevicePositions(pid);
	var posKeys = Object.keys(savedPos);
	var remappedPos = null;
	/* Room drag / room creation must never move network devices. */
	if (!(opts && opts.keepDevicePositions) && posKeys.length && oldPlan.rooms.length && newPx.length) {
		remappedPos = {};
		posKeys.forEach(function(k) {
			var pos = savedPos[k];
			var px = pos.x * oldPlan.width, py = pos.y * oldPlan.height;
			var oldRm = null;
			for (var i = 0; i < oldPlan.rooms.length; i++) {
				var r = oldPlan.rooms[i];
				if (px >= r.x && px <= r.x + r.w && py >= r.y && py <= r.y + r.h) {
					oldRm = r;
					break;
				}
			}
			var newRm = oldRm ? newPx.find(function(r) { return r.id === oldRm.id; }) : null;
			if (oldRm && newRm) {
				var fx = oldRm.w > 0 ? (px - oldRm.x) / oldRm.w : 0.5;
				var fy = oldRm.h > 0 ? (py - oldRm.y) / oldRm.h : 0.5;
				remappedPos[k] = {
					x: clamp01((newRm.x + fx * newRm.w) / base.width),
					y: clamp01((newRm.y + fy * newRm.h) / base.height)
				};
			} else {
				remappedPos[k] = pos;
			}
		});
	}
	var all = loadEdits();
	all[pid] = { rooms: clean };
	if (!storeSet(EDIT_KEY, JSON.stringify(all)))
		throw new Error(_('Unable to save floor plan edits: browser storage is full.'));
	if (remappedPos)
		saveDevicePositions(remappedPos, pid);
	return { ok: true, rooms: clean };
}

function applyRoomChange(rooms, roomId, patch, planId) {
	var list = (rooms || []).map(function(r) { return Object.assign({}, r); });
	var rm = null;
	for (var i = 0; i < list.length; i++) {
		if (list[i].id === roomId) {
			rm = list[i];
			break;
		}
	}
	if (!rm)
		return list;
	patch = patch || {};
	if (patch.name !== undefined)
		rm.name = String(patch.name).replace(/[\u0000-\u001f]/g, '').slice(0, 40);
	if (patch.mw !== undefined && isFinite(Number(patch.mw)))
		rm.mw = clampNum(Number(patch.mw), ROOM_MIN_M, ROOM_MAX_M);
	if (patch.mh !== undefined && isFinite(Number(patch.mh)))
		rm.mh = clampNum(Number(patch.mh), ROOM_MIN_M, ROOM_MAX_M);
	if (patch.area !== undefined && isFinite(Number(patch.area)) && Number(patch.area) > 0) {
		var area = clampNum(Number(patch.area), ROOM_MIN_AREA, ROOM_MAX_AREA);
		var aspect = (rm.mw > 0 && rm.mh > 0) ? (rm.mw / rm.mh) : 1;
		var nw = Math.sqrt(area * aspect);
		var nh = nw / aspect;
		if (nw > ROOM_MAX_M) {
			nw = ROOM_MAX_M;
			nh = nw / aspect;
		}
		if (nh > ROOM_MAX_M) {
			nh = ROOM_MAX_M;
			nw = nh * aspect;
		}
		if (nw < ROOM_MIN_M) {
			nw = ROOM_MIN_M;
			nh = nw / aspect;
		}
		if (nh < ROOM_MIN_M) {
			nh = ROOM_MIN_M;
			nw = nh * aspect;
		}
		rm.mw = clampNum(nw, ROOM_MIN_M, ROOM_MAX_M);
		rm.mh = clampNum(nh, ROOM_MIN_M, ROOM_MAX_M);
	}
	if (patch.name !== undefined) {
		rm.explicit = true;
		rm.nameNum = '';
	}
	if (anyRoomOverlap(list))
		list = resolveRoomOverlaps(list, roomId);
	return list;
}

function placeNewRoom(list, room, aspect) {
	if (!list.length) {
		room.mx = 0;
		room.my = 0;
		return;
	}
	var minX = Infinity, minY = Infinity, maxX = -Infinity, maxY = -Infinity;
	list.forEach(function(r) {
		minX = Math.min(minX, r.mx);
		minY = Math.min(minY, r.my);
		maxX = Math.max(maxX, r.mx + r.mw);
		maxY = Math.max(maxY, r.my + r.mh);
	});
	var target = Number(aspect) > 0.2 ? Number(aspect) : (PLAN_CANVAS_W / 680);
	var rightW = (maxX + room.mw) - minX, rightH = Math.max(maxY, minY + room.mh) - minY;
	var belowW = Math.max(maxX, minX + room.mw) - minX, belowH = (maxY + room.mh) - minY;
	var dRight = Math.abs(Math.log(Math.max(0.01, rightW / Math.max(0.01, rightH)) / target));
	var dBelow = Math.abs(Math.log(Math.max(0.01, belowW / Math.max(0.01, belowH)) / target));
	if (dBelow < dRight) {
		room.mx = minX;
		room.my = maxY;
	} else {
		room.mx = maxX;
		room.my = minY;
	}
}

function addDraftRoom(rooms, planId) {
	var list = (rooms || []).map(function(r) { return Object.assign({}, r); });
	var base = getBasePlan(planId);
	var baseName = _('New Room');
	var n = 1;
	list.forEach(function(r) {
		if (String(roomDisplayName(r)).indexOf(baseName) === 0)
			n++;
	});
	var room = {
		id: 'room-' + Date.now() + '-' + Math.floor(Math.random() * 1000),
		name: 'New Room',
		nameNum: String(n),
		kind: 'room',
		mw: 3,
		mh: 2.8,
		mx: 0,
		my: 0,
		explicit: false
	};
	placeNewRoom(list, room, base.width / base.height);
	list.push(room);
	return list;
}

function autoArrangeDraftRooms(rooms, planId) {
	var base = getBasePlan(planId);
	return shelfPackRooms((rooms || []).map(function(r) { return Object.assign({}, r); }), base.width / base.height);
}

function roomPadForPlan(planId) {
	return getBasePlan(planId).kind === 'custom' ? 24 : 34;
}

/* Translate one room by an SVG-pixel delta while leaving all device
 * positions untouched.  Other rooms move aside on commit if needed. */
function translateEditableRoom(planId, roomId, dxPx, dyPx) {
	var pid = String(planId || getPlanId());
	var rooms = getEditableRooms(pid);
	var found = false;
	for (var i = 0; i < rooms.length; i++) {
		if (rooms[i].id === roomId) {
			found = true;
			break;
		}
	}
	if (!found || !isFinite(Number(dxPx)) || !isFinite(Number(dyPx)))
		return { ok: false, rooms: rooms };
	var base = getBasePlan(pid);
	var tr = editableLayoutTransform(rooms, base.width, base.height, roomPadForPlan(pid));
	var dmX = round2(Number(dxPx) / Math.max(1, tr.scale));
	var dmY = round2(Number(dyPx) / Math.max(1, tr.scale));
	var list = rooms.map(function(r) {
		var c = Object.assign({}, r);
		if (c.id === roomId) {
			c.mx = round2(c.mx + dmX);
			c.my = round2(c.my + dmY);
		}
		return c;
	});
	return saveEditableRooms(pid, list, roomId, { keepDevicePositions: true });
}

/* Create a new room near a normalised floor-plan point (or next to the
 * existing rooms when no point is given).  Devices keep their positions. */
function addRoomAtPosition(planId, nx, ny, name) {
	var pid = String(planId || getPlanId());
	var list = getEditableRooms(pid);
	var base = getBasePlan(pid);
	var tr = editableLayoutTransform(list, base.width, base.height, roomPadForPlan(pid));
	var customName = String(name == null ? '' : name).trim().slice(0, 40);
	var room = {
		id: 'room-' + Date.now() + '-' + Math.floor(Math.random() * 1000),
		name: customName || 'New Room',
		nameNum: customName ? '' : String(list.length + 1),
		kind: 'room',
		mw: 3,
		mh: 2.8,
		mx: 0,
		my: 0,
		explicit: !!customName
	};
	var usePoint = list.length && isFinite(Number(nx)) && isFinite(Number(ny)) &&
		Number(nx) >= 0 && Number(nx) <= 1 && Number(ny) >= 0 && Number(ny) <= 1;
	if (usePoint) {
		var px = Number(nx) * base.width, py = Number(ny) * base.height;
		room.mx = round2((px - tr.offX) / tr.scale - room.mw / 2);
		room.my = round2((py - tr.offY) / tr.scale - room.mh / 2);
		if (anyRoomOverlap(list.concat([ room ])))
			placeNewRoom(list, room, base.width / base.height);
	} else {
		placeNewRoom(list, room, base.width / base.height);
	}
	list.push(room);
	return saveEditableRooms(pid, list, room.id, { keepDevicePositions: true });
}

function removeEditableRoom(planId, roomId) {
	var pid = String(planId || getPlanId());
	var list = getEditableRooms(pid);
	if (list.length <= 1)
		return { ok: false, rooms: list };
	var next = list.filter(function(r) { return r.id !== roomId; });
	if (next.length === list.length)
		return { ok: false, rooms: list };
	return saveEditableRooms(pid, next, next[next.length - 1].id, { keepDevicePositions: true });
}

function editableLayoutTransform(roomList, W, H, pad) {
	var minX = Infinity, minY = Infinity, maxX = -Infinity, maxY = -Infinity;
	(roomList || []).forEach(function(r) {
		minX = Math.min(minX, r.mx);
		minY = Math.min(minY, r.my);
		maxX = Math.max(maxX, r.mx + r.mw);
		maxY = Math.max(maxY, r.my + r.mh);
	});
	if (!isFinite(minX))
		return { scale: 10, offX: 0, offY: 0 };
	var bw = Math.max(0.1, maxX - minX);
	var bh = Math.max(0.1, maxY - minY);
	var p = Number(pad) > 0 ? Number(pad) : 30;
	var scale = Math.min((W - p * 2) / bw, (H - p * 2) / bh);
	if (!isFinite(scale) || scale <= 1)
		scale = 10;
	scale = Math.min(scale, LAYOUT_MAX_PPM);
	var totalW = bw * scale, totalH = bh * scale;
	return {
		scale: scale,
		offX: (W - totalW) / 2 - minX * scale,
		offY: (H - totalH) / 2 - minY * scale
	};
}

function layoutRoomsPx(roomList, W, H, pad, fixedTr) {
	if (!roomList || !roomList.length)
		return [];
	var tr = fixedTr || editableLayoutTransform(roomList, W, H, pad);
	return roomList.map(function(r) {
		return {
			id: r.id,
			name: r.name,
			nameNum: r.nameNum || '',
			kind: r.kind || 'room',
			explicit: !!r.explicit,
			x: round1(tr.offX + r.mx * tr.scale),
			y: round1(tr.offY + r.my * tr.scale),
			w: round1(r.mw * tr.scale),
			h: round1(r.mh * tr.scale),
			mw: r.mw,
			mh: r.mh,
			areaM2: round2(r.mw * r.mh)
		};
	});
}

function roomAreaM2(tpl, rm) {
	if (rm && isFinite(Number(rm.areaM2)) && Number(rm.areaM2) > 0)
		return Number(rm.areaM2);
	var outer = totalOuterArea(tpl || { outer: [], area: 1 });
	var ppm = Math.sqrt(outer / Math.max(1, (tpl && tpl.area) || 1));
	return Math.max(1, Math.round((rm.w * rm.h) / (ppm * ppm)));
}

function formatRoomArea(v) {
	var n = Number(v);
	if (!isFinite(n) || n <= 0)
		return '0';
	n = Math.round(n * 100) / 100;
	return String(n);
}

function roomDisplayName(rm) {
	if (!rm)
		return '';
	if (rm.explicit)
		return String(rm.name == null ? '' : rm.name);
	var base = _(String(rm.name == null ? '' : rm.name));
	return rm.nameNum ? (base + ' ' + rm.nameNum) : base;
}

function getBasePlan(planId) {
	var id = String(planId || getPlanId());
	if (id === 'custom') {
		var c = getCustomPlan();
		if (c)
			return c;
		id = DEFAULT_TEMPLATE_ID;
	}
	var tpl = findTemplate(id) || findTemplate(DEFAULT_TEMPLATE_ID) || TEMPLATES[0];
	return {
		id: tpl.id,
		kind: 'template',
		name: _(tpl.name),
		subtitle: _(tpl.subtitle),
		area: tpl.area,
		width: tpl.width,
		height: tpl.height,
		outer: tpl.outer,
		levels: tpl.levels,
		rooms: tpl.rooms,
		dataUrl: '',
		template: tpl
	};
}

function attachCustomRooms(plan) {
	var ov = getPlanOverride('custom');
	if (ov && ov.rooms.length) {
		var px = layoutRoomsPx(resolveRoomOverlaps(ov.rooms, null), plan.width, plan.height, 24);
		plan.rooms = px;
		plan.hasRooms = true;
		plan.edited = true;
	} else {
		plan.rooms = [];
		plan.hasRooms = false;
		plan.edited = false;
	}
	return plan;
}

function buildPlanById(planId) {
	var id = String(planId || getPlanId());
	var base = getBasePlan(id);
	if (base.kind === 'custom')
		return attachCustomRooms(base);
	var ov = getPlanOverride(base.id);
	if (ov && ov.rooms.length) {
		var px = layoutRoomsPx(resolveRoomOverlaps(ov.rooms, null), base.width, base.height, 34);
		var synth = {
			width: base.width,
			height: base.height,
			rooms: px,
			outer: null,
			levels: [],
			loose: true,
			area: 0
		};
		var total = 0;
		px.forEach(function(r) { total += r.areaM2; });
		base.rooms = px;
		base.outer = null;
		base.levels = [];
		base.area = round2(total);
		base.template = synth;
		base.edited = true;
		base.originalTemplate = findTemplate(base.id);
	}
	return base;
}

function getActivePlan() {
	return buildPlanById(getPlanId());
}

function roomAt(plan, nx, ny) {
	if (!plan || !Array.isArray(plan.rooms))
		return null;
	var px = Number(nx) * plan.width;
	var py = Number(ny) * plan.height;
	for (var i = 0; i < plan.rooms.length; i++) {
		var r = plan.rooms[i];
		if (px >= r.x && px <= r.x + r.w && py >= r.y && py <= r.y + r.h)
			return r;
	}
	return null;
}

function suggestRouterCenters(plan, count) {
	var n = Math.max(1, Number(count) || 1);
	var out = [];
	var rooms = (plan && Array.isArray(plan.rooms)) ? plan.rooms.slice() : [];
	if (rooms.length) {
		var living = null;
		rooms.forEach(function(r) {
			if (!living && (r.kind === 'living' || r.kind === 'dining'))
				living = r;
		});
		if (!living) {
			living = rooms.slice().sort(function(a, b) { return b.w * b.h - a.w * a.h; })[0];
		}
		out.push({ x: (living.x + living.w / 2) / plan.width, y: (living.y + living.h / 2) / plan.height });
		var rest = rooms.filter(function(r) { return r !== living; });
		var preferred = rest.filter(function(r) {
			return r.kind === 'bed' || r.kind === 'study' || r.kind === 'living' || r.kind === 'dining';
		});
		preferred.sort(function(a, b) { return b.w * b.h - a.w * a.h; });
		var others = rest.filter(function(r) { return preferred.indexOf(r) === -1; });
		others.sort(function(a, b) { return b.w * b.h - a.w * a.h; });
		var pool = preferred.concat(others);
		for (var i = 1; i < n; i++) {
			if (pool.length) {
				var rm = pool[(i - 1) % pool.length];
				var jitterX = (i > pool.length) ? 0.08 * ((i % 2) ? 1 : -1) : 0;
				var jitterY = (i > pool.length) ? 0.06 : 0;
				out.push({
					x: clamp01((rm.x + rm.w / 2) / plan.width + jitterX),
					y: clamp01((rm.y + rm.h / 2) / plan.height + jitterY)
				});
			} else {
				out.push(gridCenter(i, n));
			}
		}
		return out;
	}
	for (var k = 0; k < n; k++)
		out.push(gridCenter(k, n));
	return out;
}

function gridCenter(i, n) {
	if (i <= 0)
		return { x: 0.5, y: 0.42 };
	var slots = [
		{ x: 0.28, y: 0.34 }, { x: 0.72, y: 0.34 },
		{ x: 0.28, y: 0.66 }, { x: 0.72, y: 0.66 },
		{ x: 0.5, y: 0.74 }, { x: 0.18, y: 0.52 },
		{ x: 0.82, y: 0.52 }
	];
	return slots[(i - 1) % slots.length];
}

function clamp01(v) {
	if (!isFinite(v))
		return 0.5;
	return Math.min(0.98, Math.max(0.02, v));
}

/* ---- SVG rendering ---------------------------------------------------- */

var SAFE_SVG_TAG = /^[a-zA-Z][a-zA-Z0-9:_-]*$/;
var SAFE_SVG_ATTR = /^[a-zA-Z][a-zA-Z0-9:_-]*$/;
var SAFE_SVG_HREF = /^(?:\/(?:[^/\\"'<>\s\x00-\x1f][^\\"'<>\s\x00-\x1f]*)?|data:image\/(?:png|jpe?g|webp|gif);base64,[A-Za-z0-9+/=]+)$/i;

function safeSvgHref(v) {
	return SAFE_SVG_HREF.test(String(v == null ? '' : v)) ? String(v) : '';
}

/* Shared SVG constructor: whitelists tag/attribute names, rejects on* event
 * handlers and restricts href/xlink:href to same-origin paths or raster image
 * data URLs (PNG/JPEG/WebP/GIF; never SVG/script). */
function safeSvgNode(tag, attrs, children, doc) {
	if (!SAFE_SVG_TAG.test(String(tag || '')))
		return null;
	doc = doc || ((typeof document !== 'undefined' && document) ? document :
		((typeof globalThis !== 'undefined' && globalThis.document) ||
		 (typeof window !== 'undefined' && window.document)));
	if (!doc || typeof doc.createElementNS !== 'function')
		return null;
	var el = doc.createElementNS('http://www.w3.org/2000/svg', String(tag));
	Object.keys(attrs || {}).forEach(function(k) {
		if (attrs[k] === null || attrs[k] === undefined)
			return;
		if (!SAFE_SVG_ATTR.test(k) || /^on/i.test(k))
			return;
		var s = String(attrs[k]);
		if ((k === 'href' || k === 'xlink:href') && !safeSvgHref(s))
			return;
		el.setAttribute(k, s);
	});
	(children || []).forEach(function(c) {
		if (typeof c === 'string')
			el.appendChild(doc.createTextNode(c));
		else if (c)
			el.appendChild(c);
	});
	return el;
}

var svgNode = safeSvgNode;

function touchOuter(tpl, rm, side) {
	return (tpl.outer || []).some(function(o) {
		if (side === 'top')
			return Math.abs(rm.y - o.y) < 1 && rm.x >= o.x - 1 && rm.x + rm.w <= o.x + o.w + 1;
		if (side === 'bottom')
			return Math.abs((rm.y + rm.h) - (o.y + o.h)) < 1 && rm.x >= o.x - 1 && rm.x + rm.w <= o.x + o.w + 1;
		if (side === 'left')
			return Math.abs(rm.x - o.x) < 1 && rm.y >= o.y - 1 && rm.y + rm.h <= o.y + o.h + 1;
		if (side === 'right')
			return Math.abs((rm.x + rm.w) - (o.x + o.w)) < 1 && rm.y >= o.y - 1 && rm.y + rm.h <= o.y + o.h + 1;
		return false;
	});
}

function sideShared(rooms, rm, side) {
	var eps = 2;
	var wallPos = (side === 'top') ? rm.y : (side === 'bottom') ? rm.y + rm.h : (side === 'left') ? rm.x : rm.x + rm.w;
	var a1 = (side === 'top' || side === 'bottom') ? rm.x : rm.y;
	var a2 = (side === 'top' || side === 'bottom') ? rm.x + rm.w : rm.y + rm.h;
	for (var i = 0; i < rooms.length; i++) {
		var o = rooms[i];
		if (o === rm)
			continue;
		if (side === 'top' || side === 'bottom') {
			if (Math.abs(o.y - wallPos) > eps && Math.abs(o.y + o.h - wallPos) > eps)
				continue;
			var lo = Math.max(a1, o.x), hi = Math.min(a2, o.x + o.w);
			if (hi - lo > 8)
				return true;
		} else {
			if (Math.abs(o.x - wallPos) > eps && Math.abs(o.x + o.w - wallPos) > eps)
				continue;
			var lo2 = Math.max(a1, o.y), hi2 = Math.min(a2, o.y + o.h);
			if (hi2 - lo2 > 8)
				return true;
		}
	}
	return false;
}

/* Assign one of six original pastel tones so rooms sharing a wall never
 * receive the same fill.  Purely procedural colouring of our own schematic
 * rectangles; no external floor plan image or tracing data is used. */
function roomsShareWall(a, b) {
	var eps = 2;
	var horiz = (Math.abs((a.y + a.h) - b.y) < eps || Math.abs(a.y - (b.y + b.h)) < eps) &&
		(Math.min(a.x + a.w, b.x + b.w) - Math.max(a.x, b.x) > 8);
	var vert = (Math.abs((a.x + a.w) - b.x) < eps || Math.abs(a.x - (b.x + b.w)) < eps) &&
		(Math.min(a.y + a.h, b.y + b.h) - Math.max(a.y, b.y) > 8);
	return horiz || vert;
}

function assignRoomTones(rooms) {
	var list = Array.isArray(rooms) ? rooms : [];
	var tones = [];
	list.forEach(function(rm, i) {
		var use = {};
		list.forEach(function(o, j) {
			if (j !== i && roomsShareWall(rm, o))
				use[tones[j]] = (use[tones[j]] || 0) + 1;
		});
		var pick = i % 6, best = 7;
		for (var k = 0; k < 6; k++) {
			var cand = (pick + k) % 6;
			var cost = use[cand] || 0;
			if (cost < best) {
				best = cost;
				pick = cand;
			}
			if (cost === 0)
				break;
		}
		tones.push(pick);
	});
	return tones;
}

function addRoomFurniture(rm, out) {
	var x = rm.x, y = rm.y, w = rm.w, h = rm.h;
	if (w < 80 || h < 70)
		return;
	if (rm.kind === 'bed') {
		var bw = Math.min(w * 0.52, 170), bh = Math.min(h * 0.52, 132);
		var bx = x + w - bw - 16, by = y + h - bh - 16;
		out.push(svgNode('rect', { 'class': 'zmesh-fp-furn', x: round1(bx), y: round1(by), width: round1(bw), height: round1(bh), rx: 10 }));
		out.push(svgNode('rect', { 'class': 'zmesh-fp-furn-soft', x: round1(bx + bw * 0.12), y: round1(by + 10), width: round1(bw * 0.3), height: round1(bh * 0.55), rx: 6 }));
		if (bw > 110)
			out.push(svgNode('rect', { 'class': 'zmesh-fp-furn-soft', x: round1(bx + bw * 0.56), y: round1(by + 10), width: round1(bw * 0.3), height: round1(bh * 0.55), rx: 6 }));
	} else if (rm.kind === 'living') {
		var sw = Math.min(w * 0.5, 230), sh = 34;
		var sx = x + 16, sy = y + h - sh - 18;
		out.push(svgNode('rect', { 'class': 'zmesh-fp-furn', x: round1(sx), y: round1(sy), width: round1(sw), height: sh, rx: 9 }));
		out.push(svgNode('rect', { 'class': 'zmesh-fp-furn', x: round1(sx), y: round1(sy - 26), width: 34, height: 30, rx: 8 }));
		out.push(svgNode('ellipse', { 'class': 'zmesh-fp-furn-soft', cx: round1(sx + sw * 0.5), cy: round1(sy - 24), rx: round1(Math.min(46, sw * 0.24)), ry: 20 }));
	} else if (rm.kind === 'dining') {
		var tw = Math.min(w * 0.48, 120), th = Math.min(h * 0.34, 64);
		var tx = x + w / 2 - tw / 2, ty = y + h / 2 - th / 2;
		out.push(svgNode('rect', { 'class': 'zmesh-fp-furn', x: round1(tx), y: round1(ty), width: round1(tw), height: round1(th), rx: 12 }));
		[ -1, 1 ].forEach(function(sx2) {
			[ -1, 1 ].forEach(function(sy2) {
				out.push(svgNode('circle', {
					'class': 'zmesh-fp-furn-soft',
					cx: round1(tx + tw / 2 + sx2 * (tw / 2 + 14)),
					cy: round1(ty + th / 2 + sy2 * (th / 2 + 12)),
					r: 8
				}));
			});
		});
	} else if (rm.kind === 'kitchen') {
		var cw = Math.max(40, w * 0.22);
		out.push(svgNode('rect', { 'class': 'zmesh-fp-furn', x: round1(x + 14), y: round1(y + 14), width: round1(w - 28), height: round1(Math.min(30, cw)), rx: 7 }));
		out.push(svgNode('rect', { 'class': 'zmesh-fp-furn-soft', x: round1(x + w - 54), y: round1(y + 52), width: 30, height: Math.max(30, h * 0.3), rx: 7 }));
	} else if (rm.kind === 'bath') {
		var bathW = Math.min(w * 0.5, 100), bathH = Math.min(h * 0.34, 56);
		out.push(svgNode('rect', { 'class': 'zmesh-fp-furn', x: round1(x + 14), y: round1(y + 14), width: round1(bathW), height: round1(bathH), rx: 14 }));
		out.push(svgNode('circle', { 'class': 'zmesh-fp-furn-soft', cx: round1(x + w - 30), cy: round1(y + 32), r: 13 }));
		out.push(svgNode('rect', { 'class': 'zmesh-fp-furn-soft', x: round1(x + w - 42), y: round1(y + h - 58), width: 26, height: 36, rx: 10 }));
	} else if (rm.kind === 'study') {
		var dw2 = Math.min(w * 0.6, 130);
		out.push(svgNode('rect', { 'class': 'zmesh-fp-furn', x: round1(x + 16), y: round1(y + h - 48), width: round1(dw2), height: 24, rx: 7 }));
		out.push(svgNode('circle', { 'class': 'zmesh-fp-furn-soft', cx: round1(x + 16 + dw2 / 2), cy: round1(y + h - 64), r: 10 }));
	} else if (rm.kind === 'stairs') {
		for (var i = 0; i < 6; i++) {
			var sx3 = x + 24 + i * ((w - 48) / 6);
			out.push(svgNode('line', {
				'class': 'zmesh-fp-furn-line',
				x1: round1(sx3), y1: round1(y + 24), x2: round1(sx3), y2: round1(y + h - 28)
			}));
		}
		out.push(svgNode('path', {
			'class': 'zmesh-fp-furn-line',
			d: 'M ' + round1(x + 28) + ' ' + round1(y + h - 32) + ' L ' + round1(x + w - 30) + ' ' + round1(y + 26),
			'stroke-dasharray': '5 5'
		}));
	} else if (rm.kind === 'balcony') {
		out.push(svgNode('circle', { 'class': 'zmesh-fp-furn-soft', cx: round1(x + w - 34), cy: round1(y + h - 34), r: 13 }));
		out.push(svgNode('circle', { 'class': 'zmesh-fp-furn-soft', cx: round1(x + w - 62), cy: round1(y + h - 26), r: 8 }));
	} else if (rm.kind === 'entry') {
		out.push(svgNode('rect', { 'class': 'zmesh-fp-furn', x: round1(x + 14), y: round1(y + h - 40), width: round1(Math.min(86, w * 0.42)), height: 20, rx: 6 }));
	}
}

function collectDoors(tpl) {
	var doors = [];
	var used = [];
	tpl.rooms.forEach(function(rm, idx) {
		var best = null;
		tpl.rooms.forEach(function(o, j) {
			if (j === idx)
				return;
			var horizontal = Math.abs((rm.y + rm.h) - o.y) < 1 || Math.abs(rm.y - (o.y + o.h)) < 1;
			if (horizontal) {
				var x1 = Math.max(rm.x, o.x), x2 = Math.min(rm.x + rm.w, o.x + o.w);
				if (x2 - x1 > 80 && (!best || (x2 - x1) > best.len)) {
					var pos = Math.abs((rm.y + rm.h) - o.y) < 1 ? rm.y + rm.h : rm.y;
					var dir = Math.abs((rm.y + rm.h) - o.y) < 1 ? 1 : -1;
					best = { side: 'h', len: x2 - x1, a: x1, b: x2, pos: pos, dir: dir };
				}
			}
			var vertical = Math.abs((rm.x + rm.w) - o.x) < 1 || Math.abs(rm.x - (o.x + o.w)) < 1;
			if (vertical) {
				var y1 = Math.max(rm.y, o.y), y2 = Math.min(rm.y + rm.h, o.y + o.h);
				if (y2 - y1 > 80 && (!best || (y2 - y1) > best.len)) {
					var posV = Math.abs((rm.x + rm.w) - o.x) < 1 ? rm.x + rm.w : rm.x;
					var dirV = Math.abs((rm.x + rm.w) - o.x) < 1 ? 1 : -1;
					best = { side: 'v', len: y2 - y1, a: y1, b: y2, pos: posV, dir: dirV };
				}
			}
		});
		if (!best)
			return;
		var c = (best.a + best.b) / 2;
		for (var k = 0; k < used.length; k++) {
			if (used[k].side === best.side && Math.abs(used[k].pos - best.pos) < 2 && Math.abs(used[k].c - c) < 92)
				return;
		}
		used.push({ side: best.side, pos: best.pos, c: c });
		doors.push({ side: best.side, pos: best.pos, c: c, dir: best.dir, len: best.len });
	});
	return doors;
}

function textWidthApprox(str, fontSize) {
	var w = 0;
	for (var i = 0; i < str.length; i++) {
		var ch = str.charAt(i);
		if (/[\u2E80-\u9FFF\uF900-\uFAFF\uFF00-\uFFEF]/.test(ch))
			w += fontSize;
		else if (ch === ' ')
			w += fontSize * 0.32;
		else
			w += fontSize * 0.58;
	}
	return w;
}

function fitLabelText(str, maxWidth, fontSize) {
	str = String(str == null ? '' : str).replace(/\s+/g, ' ').trim();
	if (!str)
		return '';
	if (textWidthApprox(str, fontSize) <= maxWidth)
		return str;
	var ell = '…';
	var ellW = textWidthApprox(ell, fontSize);
	var out = '';
	var used = 0;
	for (var i = 0; i < str.length; i++) {
		var ch = str.charAt(i);
		var cw = textWidthApprox(ch, fontSize);
		if (used + cw + ellW > maxWidth)
			break;
		out += ch;
		used += cw;
	}
	return out ? (out + ell) : ell;
}

function addRoomLabels(tpl, rm, out) {
	var w = rm.w, h = rm.h;
	var padX = w < 100 ? 7 : (w < 160 ? 10 : 13);
	var padTop = h < 80 ? 6 : (h < 120 ? 9 : 12);
	var fontSize = (w < 100 || h < 76) ? 9.5 : ((w < 160 || h < 116) ? 11 : ((w < 220 || h < 150) ? 12.2 : 13.5));
	var maxW = w - padX * 2;
	if (maxW < 20)
		return;
	var name = roomDisplayName(rm) || _('Room');
	var nameTxt = fitLabelText(name, maxW, fontSize);
	var areaTxt = formatRoomArea(roomAreaM2(tpl, rm)) + ' m²';
	var areaFont = Math.max(8.5, Math.min(11, fontSize * 0.78));
	var showArea = (h >= fontSize + areaFont + padTop + 10) && maxW >= 28;
	var baseY = rm.y + padTop + fontSize * 0.82;
	out.push(svgNode('text', {
		'class': 'zmesh-fp-label',
		'data-room-id': rm.id,
		'x': round1(rm.x + padX),
		'y': round1(baseY),
		'text-anchor': 'start',
		'font-size': round1(fontSize)
	}, [ nameTxt ]));
	if (showArea) {
		out.push(svgNode('text', {
			'class': 'zmesh-fp-area',
			'data-room-id': rm.id,
			'x': round1(rm.x + padX),
			'y': round1(baseY + areaFont + 4),
			'text-anchor': 'start',
			'font-size': round1(areaFont)
		}, [ areaTxt ]));
	}
}

function buildTemplateArtwork(tpl) {
	var out = [];
	var loose = !!tpl.loose;
	if (loose) {
		tpl.rooms.forEach(function(rm) {
			out.push(svgNode('rect', { 'class': 'zmesh-fp-board', x: round1(rm.x - 5), y: round1(rm.y - 5), width: round1(rm.w + 10), height: round1(rm.h + 10), rx: 16 }));
		});
		tpl.rooms.forEach(function(rm) {
			out.push(svgNode('rect', { 'class': 'zmesh-fp-floor', x: rm.x, y: rm.y, width: rm.w, height: rm.h, rx: 10 }));
		});
	} else {
		(tpl.outer || []).forEach(function(o) {
			out.push(svgNode('rect', { 'class': 'zmesh-fp-board', x: o.x - 8, y: o.y - 8, width: o.w + 16, height: o.h + 16, rx: 24 }));
		});
		(tpl.outer || []).forEach(function(o) {
			out.push(svgNode('rect', { 'class': 'zmesh-fp-floor', x: o.x, y: o.y, width: o.w, height: o.h, rx: 12 }));
		});
	}
	var tones = assignRoomTones(tpl.rooms);
	tpl.rooms.forEach(function(rm, i) {
		out.push(svgNode('rect', {
			'class': 'zmesh-fp-roomfill zmesh-fp-tone' + tones[i],
			x: rm.x, y: rm.y, width: rm.w, height: rm.h, rx: 4,
			'data-room-id': rm.id
		}));
	});
	tpl.rooms.forEach(function(rm) {
		addRoomFurniture(rm, out);
	});
	tpl.rooms.forEach(function(rm) {
		out.push(svgNode('rect', { 'class': 'zmesh-fp-wall', x: rm.x, y: rm.y, width: rm.w, height: rm.h, rx: 4 }));
	});
	if (!loose) {
		(tpl.outer || []).forEach(function(o) {
			out.push(svgNode('rect', { 'class': 'zmesh-fp-outline', x: o.x, y: o.y, width: o.w, height: o.h, rx: 12 }));
		});
	}
	tpl.rooms.forEach(function(rm) {
		[ 'top', 'bottom', 'left', 'right' ].forEach(function(side) {
			var exposed = loose ? !sideShared(tpl.rooms, rm, side) : touchOuter(tpl, rm, side);
			if (!exposed)
				return;
			var horiz = (side === 'top' || side === 'bottom');
			var span = horiz ? rm.w : rm.h;
			if (span < 110)
				return;
			var wlen = Math.min(180, Math.max(64, span * 0.48));
			var center = horiz ? (rm.x + rm.w / 2) : (rm.y + rm.h / 2);
			var wallPos = (side === 'top') ? rm.y : ((side === 'bottom') ? rm.y + rm.h : ((side === 'left') ? rm.x : rm.x + rm.w));
			if (horiz) {
				out.push(svgNode('rect', {
					'class': 'zmesh-fp-window',
					x: round1(center - wlen / 2), y: round1(wallPos - 5), width: round1(wlen), height: 10, rx: 4
				}));
				out.push(svgNode('line', {
					'class': 'zmesh-fp-window-line',
					x1: round1(center - wlen / 2 + 4), y1: round1(wallPos), x2: round1(center + wlen / 2 - 4), y2: round1(wallPos)
				}));
			} else {
				out.push(svgNode('rect', {
					'class': 'zmesh-fp-window',
					x: round1(wallPos - 5), y: round1(center - wlen / 2), width: 10, height: round1(wlen), rx: 4
				}));
				out.push(svgNode('line', {
					'class': 'zmesh-fp-window-line',
					x1: round1(wallPos), y1: round1(center - wlen / 2 + 4), x2: round1(wallPos), y2: round1(center + wlen / 2 - 4)
				}));
			}
		});
	});
	collectDoors(tpl).forEach(function(d) {
		var dw = Math.min(70, Math.max(46, d.len * 0.42));
		if (d.side === 'h') {
			out.push(svgNode('rect', {
				'class': 'zmesh-fp-door-gap',
				x: round1(d.c - dw / 2), y: round1(d.pos - 5.5), width: round1(dw), height: 11, rx: 2
			}));
			var hx = d.c - dw / 2, hy = d.pos;
			var sweep = d.dir > 0 ? 0 : 1;
			out.push(svgNode('path', {
				'class': 'zmesh-fp-door',
				d: 'M ' + round1(hx) + ' ' + round1(hy) +
				   ' L ' + round1(hx) + ' ' + round1(hy + d.dir * dw) +
				   ' A ' + round1(dw) + ' ' + round1(dw) + ' 0 0 ' + sweep + ' ' +
				   round1(d.c + dw / 2) + ' ' + round1(hy)
			}));
		} else {
			out.push(svgNode('rect', {
				'class': 'zmesh-fp-door-gap',
				x: round1(d.pos - 5.5), y: round1(d.c - dw / 2), width: 11, height: round1(dw), rx: 2
			}));
			var vx = d.pos, vy = d.c - dw / 2;
			var sweepV = d.dir > 0 ? 1 : 0;
			out.push(svgNode('path', {
				'class': 'zmesh-fp-door',
				d: 'M ' + round1(vx) + ' ' + round1(vy) +
				   ' L ' + round1(vx + d.dir * dw) + ' ' + round1(vy) +
				   ' A ' + round1(dw) + ' ' + round1(dw) + ' 0 0 ' + sweepV + ' ' +
				   round1(vx) + ' ' + round1(vy + dw)
			}));
		}
	});
	tpl.rooms.forEach(function(rm) {
		addRoomLabels(tpl, rm, out);
	});
	(tpl.levels || []).forEach(function(lv) {
		out.push(svgNode('text', {
			'class': 'zmesh-fp-level',
			x: lv.x, y: lv.y,
			'text-anchor': 'middle'
		}, [ _(lv.label) ]));
	});
	return out;
}

function buildCustomArtwork(plan) {
	var W = plan.width, H = plan.height;
	var out = [
		svgNode('rect', { 'class': 'zmesh-fp-board', x: 0, y: 0, width: W, height: H, rx: 24 }),
		svgNode('rect', { 'class': 'zmesh-fp-floor', x: 8, y: 8, width: W - 16, height: H - 16, rx: 14 }),
		svgNode('image', {
			'class': 'zmesh-fp-customimg',
			href: plan.dataUrl,
			x: 8, y: 8, width: W - 16, height: H - 16,
			preserveAspectRatio: 'xMidYMid meet'
		}),
		svgNode('rect', { 'class': 'zmesh-fp-outline', x: 8, y: 8, width: W - 16, height: H - 16, rx: 14 })
	];
	if (Array.isArray(plan.rooms) && plan.rooms.length) {
		var tones = assignRoomTones(plan.rooms);
		plan.rooms.forEach(function(rm, idx) {
			out.push(svgNode('rect', {
				'class': 'zmesh-fp-roomfill zmesh-fp-overlay-room zmesh-fp-tone' + tones[idx],
				'data-room-id': rm.id,
				x: rm.x, y: rm.y, width: rm.w, height: rm.h, rx: 8
			}, [ svgNode('title', {}, [ roomDisplayName(rm) ]) ]));
		});
		plan.rooms.forEach(function(rm) {
			out.push(svgNode('rect', {
				'class': 'zmesh-fp-overlay-wall',
				'data-room-id': rm.id,
				x: rm.x, y: rm.y, width: rm.w, height: rm.h, rx: 8
			}));
		});
		plan.rooms.forEach(function(rm) {
			addRoomLabels(plan, rm, out);
		});
	}
	return out;
}

function buildBackgroundGroup(plan) {
	var g = svgNode('g', { 'class': 'zmesh-fp-art' });
	if (!plan)
		return g;
	var nodes = (plan.kind === 'custom') ? buildCustomArtwork(plan) : buildTemplateArtwork(plan.template || plan);
	nodes.forEach(function(n) { g.appendChild(n); });
	return g;
}

function buildRoomOverlayGroup(plan) {
	var g = svgNode('g', { 'class': 'zmesh-fp-rooms' });
	if (!plan || !Array.isArray(plan.rooms))
		return g;
	plan.rooms.forEach(function(rm) {
		g.appendChild(svgNode('rect', {
			'class': 'zmesh-fp-roomhit',
			x: round1(rm.x - 2), y: round1(rm.y - 2), width: round1(rm.w + 4), height: round1(rm.h + 4), rx: 6,
			'data-room-id': rm.id
		}));
	});
	return g;
}

function buildPreviewSvg(obj) {
	var W = 1000, H = 680;
	if (!obj) {
		return svgNode('svg', {
			'class': 'zmesh-fp-preview-svg',
			'viewBox': '0 0 1000 680',
			'preserveAspectRatio': 'xMidYMid meet',
			'aria-hidden': 'true'
		});
	}
	W = Number(obj.width) > 0 ? Number(obj.width) : 1000;
	H = Number(obj.height) > 0 ? Number(obj.height) : 680;
	var svg = svgNode('svg', {
		'class': 'zmesh-fp-preview-svg',
		'viewBox': '0 0 ' + W + ' ' + H,
		'preserveAspectRatio': 'xMidYMid meet',
		'aria-hidden': 'true'
	});
	var nodes;
	if (obj.kind === 'custom')
		nodes = buildCustomArtwork(obj);
	else if (obj.template)
		nodes = buildTemplateArtwork(obj.template);
	else
		nodes = buildTemplateArtwork(obj);
	nodes.forEach(function(n) { svg.appendChild(n); });
	return svg;
}

function buildPreviewForId(planId) {
	var id = String(planId || getPlanId());
	if (id === 'custom' && !getCustomPlan())
		id = DEFAULT_TEMPLATE_ID;
	return buildPreviewSvg(buildPlanById(id));
}

function roomPadForPlan(planId) {
	var base = getBasePlan(planId);
	return base && base.kind === 'custom' ? 24 : 34;
}

function editableLayoutTransformForRooms(rooms, planId) {
	var base = getBasePlan(planId);
	return editableLayoutTransform(rooms, base.width, base.height, roomPadForPlan(planId));
}

function resolveDraftRooms(rooms, pinnedId) {
	return resolveRoomOverlaps(rooms || [], pinnedId || null);
}

function attachEditorRoomDrag(svg, opts) {
	if (!svg || !opts || typeof opts.onMove !== 'function')
		return;
	var hits = svg.querySelectorAll('.zmesh-fp-editor-hit');
	if (!hits || !hits.length)
		return;
	/* The stage stays mounted while the preview SVG is rebuilt on each move.
	 * Capturing the pointer here keeps touch pointers alive across rebuilds
	 * instead of losing implicit capture on the removed hit rect. */
	var stage = svg.parentElement || svg;
	var active = null;
	var rafId = 0;

	function liveSvg() {
		return stage.querySelector && stage.querySelector('svg') || svg;
	}
	function screenScale() {
		var el = liveSvg();
		var vb = String(el.getAttribute('viewBox') || '0 0 1000 680').trim().split(/\s+/);
		var vw = Number(vb[2]) > 0 ? Number(vb[2]) : 1000;
		var rect = el.getBoundingClientRect();
		return rect.width > 0 ? (rect.width / vw) : 1;
	}
	function flushMove() {
		rafId = 0;
		if (!active || !active.pending)
			return;
		var p = active.pending;
		active.pending = null;
		var dx = (p.clientX - active.clientX) / active.scale;
		var dy = (p.clientY - active.clientY) / active.scale;
		if (!active.moved && Math.abs(dx) < 3 && Math.abs(dy) < 3)
			return;
		active.moved = true;
		opts.onMove(active.rid, dx, dy);
	}
	function onMove(ev) {
		if (!active || (active.pointerId != null && ev.pointerId !== active.pointerId))
			return;
		active.pending = { clientX: ev.clientX, clientY: ev.clientY };
		if (!rafId)
			rafId = window.requestAnimationFrame(flushMove);
		if (ev.cancelable)
			ev.preventDefault();
	}
	function onUp(ev) {
		if (!active || (ev && ev.pointerId != null && ev.pointerId !== active.pointerId))
			return;
		if (rafId) {
			window.cancelAnimationFrame(rafId);
			rafId = 0;
		}
		flushMove();
		var cur = active;
		active = null;
		stage.classList.remove('is-room-dragging');
		if (cur.pointerId != null) {
			try { stage.releasePointerCapture(cur.pointerId); } catch (e) {}
		}
		window.removeEventListener('pointermove', onMove);
		window.removeEventListener('pointerup', onUp);
		window.removeEventListener('pointercancel', onUp);
		stage.removeEventListener('lostpointercapture', onUp);
		if (typeof opts.onEnd === 'function')
			opts.onEnd(cur.rid, cur.moved);
	}
	Array.prototype.forEach.call(hits, function(hit) {
		hit.addEventListener('pointerdown', function(ev) {
			if (active || (ev.button !== undefined && ev.button !== 0))
				return;
			var rid = hit.getAttribute('data-editor-room-id');
			if (!rid)
				return;
			var sc = screenScale();
			if (typeof opts.onStart === 'function')
				opts.onStart(rid);
			active = {
				rid: rid,
				clientX: ev.clientX,
				clientY: ev.clientY,
				scale: sc,
				pointerId: ev.pointerId != null ? ev.pointerId : null,
				pending: null,
				moved: false
			};
			stage.classList.add('is-room-dragging');
			if (active.pointerId != null) {
				try { stage.setPointerCapture(active.pointerId); } catch (e) {}
			}
			window.addEventListener('pointermove', onMove, { passive: false });
			window.addEventListener('pointerup', onUp);
			window.addEventListener('pointercancel', onUp);
			stage.addEventListener('lostpointercapture', onUp);
			if (ev.cancelable)
				ev.preventDefault();
		});
		hit.addEventListener('dragstart', function(ev) { ev.preventDefault(); });
	});
}

function buildEditorPreviewSvg(rooms, planId, opts) {
	var base = getBasePlan(planId);
	var list = Array.isArray(rooms) ? rooms : [];
	opts = opts || {};
	var skipResolve = !!opts.skipResolve;
	var fixedTr = opts.transform || null;
	var pxList = list.length ?
		layoutRoomsPx(skipResolve ? list : resolveRoomOverlaps(list, null), base.width, base.height, roomPadForPlan(planId), fixedTr) : [];
	var svg;
	if (base.kind === 'custom') {
		var c = Object.assign({}, base);
		c.rooms = pxList;
		c.hasRooms = !!pxList.length;
		c.edited = !!pxList.length;
		svg = buildPreviewSvg(c);
	} else if (pxList.length) {
		var synth = {
			width: base.width,
			height: base.height,
			rooms: pxList,
			outer: null,
			levels: [],
			loose: true,
			area: 0
		};
		var plan = Object.assign({}, base, {
			rooms: pxList,
			outer: null,
			levels: [],
			template: synth,
			edited: true
		});
		svg = buildPreviewSvg(plan);
	} else {
		svg = buildPreviewSvg(base);
	}
	if (opts.interactive !== false && pxList.length) {
		var hitLayer = svgNode('g', { 'class': 'zmesh-fp-editor-hits' });
		pxList.forEach(function(rm) {
			hitLayer.appendChild(svgNode('rect', {
				'class': 'zmesh-fp-editor-hit',
				'x': round1(rm.x), 'y': round1(rm.y),
				'width': round1(rm.w), 'height': round1(rm.h),
				'rx': 5,
				'data-editor-room-id': rm.id
			}));
		});
		svg.appendChild(hitLayer);
	}
	return svg;
}

/* ---- Export / import of locally saved floor plan configuration -------- */
/* The coverage toggle key is owned by zmesh.coverage; keep this literal in
 * sync so a backup restores the full visual state of the floor plan. */
var COVERAGE_KEY = 'zmesh.fp.coverage.v1';
var EXPORT_FORMAT = 'zmesh-floorplan';
var EXPORT_VERSION = 1;
var EXPORT_MAX_LEN = 3500000;

function exportState() {
	var rawCustom = storeGet(CUSTOM_KEY);
	var custom = null;
	if (rawCustom) {
		try {
			var co = JSON.parse(rawCustom);
			var du = sanitizeDataUrl(co && co.dataUrl);
			if (du) {
				var asp = Number(co.aspect);
				custom = {
					dataUrl: du,
					name: String(co.name || '').slice(0, 80),
					aspect: isFinite(asp) && asp > 0 ? clampNum(asp, 0.3, 2.0) : (720 / 1000)
				};
			}
		} catch (e) {}
	}
	return {
		format: EXPORT_FORMAT,
		version: EXPORT_VERSION,
		exportedAt: new Date().toISOString(),
		layoutMode: getLayoutMode() === 'topology' ? 'topology' : 'floorplan',
		planId: getPlanId(),
		coverage: storeGet(COVERAGE_KEY) === '1',
		custom: custom,
		positions: loadAllPositions(),
		edits: loadEdits()
	};
}

function sanitizeExportedEdits(obj) {
	var out = {};
	if (!obj || typeof obj !== 'object' || Array.isArray(obj))
		return out;
	Object.keys(obj).slice(0, 40).forEach(function(pid) {
		if (!/^[A-Za-z0-9_-]{1,64}$/.test(pid))
			return;
		var entry = obj[pid];
		if (!entry || !Array.isArray(entry.rooms) || entry.rooms.length > 60)
			return;
		var rooms = entry.rooms.map(function(r, idx) { return normalizeRoom(r, idx); });
		if (rooms.length)
			out[pid] = { rooms: rooms };
	});
	return out;
}

function sanitizeExportedPositions(obj) {
	var out = {};
	if (!obj || typeof obj !== 'object' || Array.isArray(obj))
		return out;
	Object.keys(obj).slice(0, 40).forEach(function(pid) {
		if (!/^[A-Za-z0-9_-]{1,64}$/.test(pid))
			return;
		var clean = sanitizePositionMap(obj[pid]);
		if (Object.keys(clean).length)
			out[pid] = clean;
	});
	return out;
}

function importState(obj) {
	if (!obj || typeof obj !== 'object' || obj.format !== EXPORT_FORMAT || +obj.version !== EXPORT_VERSION)
		throw new Error(_('Unsupported floor plan configuration file.'));
	var custom = null;
	if (obj.custom != null) {
		if (typeof obj.custom !== 'object' || Array.isArray(obj.custom))
			throw new Error(_('Invalid custom floor plan image in the configuration file.'));
		var du = sanitizeDataUrl(obj.custom.dataUrl);
		if (!du || du.length > MAX_CUSTOM_DATA_LEN)
			throw new Error(_('Invalid custom floor plan image in the configuration file.'));
		var asp = Number(obj.custom.aspect);
		custom = {
			dataUrl: du,
			name: String(obj.custom.name || '').replace(/[\u0000-\u001f]/g, '').slice(0, 80),
			aspect: isFinite(asp) && asp > 0 ? clampNum(asp, 0.3, 2.0) : (720 / 1000)
		};
	}
	var validPlans = TEMPLATES.map(function(t) { return t.id; });
	if (custom)
		validPlans.push('custom');
	var planId = validPlans.indexOf(String(obj.planId)) >= 0 ? String(obj.planId) : DEFAULT_TEMPLATE_ID;
	var positions = sanitizeExportedPositions(obj.positions);
	var edits = sanitizeExportedEdits(obj.edits);
	var layoutMode = (obj.layoutMode === 'topology') ? 'topology' : 'floorplan';
	var coverage = obj.coverage === true;
	/* Keep the imported custom image within the router-side topology_ui.json
	 * ceiling (650000 chars for zmesh.fp.custom.v1, 700000 total), matching
	 * saveCustomPlan() and rpcd/ucode/luci.zmesh. */
	var customPayload = custom ? JSON.stringify(custom) : '';
	if (customPayload.length > 650000)
		throw new Error(_('Could not save the floor plan: browser storage is full. Try a smaller image.'));
	/* Validate everything before writing so a malformed file never wipes state. */
	if (custom && !storeSet(CUSTOM_KEY, customPayload))
		throw new Error(_('Could not save the imported floor plan: browser storage is full.'));
	if (!custom)
		storeRemove(CUSTOM_KEY);
	if (!storeSet(POS_KEY, JSON.stringify(positions)) ||
	    !storeSet(EDIT_KEY, JSON.stringify(edits)) ||
	    !storeSet(PLAN_KEY, planId) ||
	    !storeSet(MODE_KEY, layoutMode))
		throw new Error(_('Could not save the imported floor plan: browser storage is full.'));
	return {
		planId: planId,
		layoutMode: layoutMode,
		coverage: coverage,
		hasCustom: !!custom,
		rooms: (edits[planId] && edits[planId].rooms) ? edits[planId].rooms.length : 0
	};
}

return baseclass.extend({
	exportState: exportState,
	importState: importState,
	listTemplates: listTemplates,
	getTemplate: getTemplate,
	safeSvgNode: safeSvgNode,
	safeSvgHref: safeSvgHref,
	normalizeRoom: normalizeRoom,
	getLayoutMode: getLayoutMode,
	setLayoutMode: setLayoutMode,
	getPlanId: getPlanId,
	setPlanId: setPlanId,
	getActivePlan: getActivePlan,
	getCustomPlan: getCustomPlan,
	saveCustomPlan: saveCustomPlan,
	clearCustomPlan: clearCustomPlan,
	importImageFile: importImageFile,
	getDevicePositions: getDevicePositions,
	saveDevicePositions: saveDevicePositions,
	clearDevicePositions: clearDevicePositions,
	roomAt: roomAt,
	roomDisplayName: roomDisplayName,
	suggestRouterCenters: suggestRouterCenters,
	buildBackgroundGroup: buildBackgroundGroup,
	buildRoomOverlayGroup: buildRoomOverlayGroup,
	buildPreviewSvg: buildPreviewSvg,
	buildPreviewForId: buildPreviewForId,
	getEditableRooms: getEditableRooms,
	saveEditableRooms: saveEditableRooms,
	resetPlanEdits: resetPlanEdits,
	hasPlanEdits: hasPlanEdits,
	applyRoomChange: applyRoomChange,
	addDraftRoom: addDraftRoom,
	autoArrangeDraftRooms: autoArrangeDraftRooms,
	translateEditableRoom: translateEditableRoom,
	addRoomAtPosition: addRoomAtPosition,
	removeEditableRoom: removeEditableRoom,
	editableLayoutTransformForRooms: editableLayoutTransformForRooms,
	resolveDraftRooms: resolveDraftRooms,
	attachEditorRoomDrag: attachEditorRoomDrag,
	buildEditorPreviewSvg: buildEditorPreviewSvg,
	setPersistHandler: setPersistHandler,
	hasPendingPersist: hasPendingPersist,
	hydrateStore: hydrateStore,
	storeGet: storeGet,
	storeSet: storeSet,
	storeRemove: storeRemove
});
