// SPDX-License-Identifier: GPL-2.0-only
'use strict';
'require baseclass';
'require zmesh.floorplan_templates as floorplan_templates';

/*
 * Floor plan support for the ZMesh topology view.
 *
 * All built-in templates are original schematic drawings defined in the
 * zmesh.floorplan_templates module as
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
/* Half-gap between adjacent rooms so corridors read as open space. */
var FLOOR_CORRIDOR_INSET = 7;
var FLOOR_GRAIN_SEQ = 0;
var CUSTOM_PLAN_MIN_H = 420;
var CUSTOM_PLAN_MAX_H = 1320;
var MAX_CUSTOM_DATA_LEN = 2600000;
var ROOM_MIN_M = 0.8;
var ROOM_MAX_M = 40;
var ROOM_MIN_AREA = ROOM_MIN_M * ROOM_MIN_M;
var ROOM_MAX_AREA = ROOM_MAX_M * ROOM_MAX_M;
var LAYOUT_MAX_PPM = 160;

/* Template catalogue lives in its own LuCI module.  Legacy Node harnesses that
 * evaluate floorplan.js with a bare Function() do not resolve LuCI 'require'
 * lines; read the shipped sibling module directly in that Node-only case so
 * there is still a single source of truth for all 27 templates. */
function loadNodeTemplateModule() {
	if (typeof process === 'undefined' || !process.versions || !process.versions.node)
		return null;
	var builtin = (typeof process.getBuiltinModule === 'function') ?
		process.getBuiltinModule :
		(process.mainModule && typeof process.mainModule.require === 'function' ?
			process.mainModule.require.bind(process.mainModule) : null);
	if (!builtin)
		return null;
	try {
		var fs = builtin('fs');
		var path = builtin('path');
		var bases = [];
		if (process.mainModule && process.mainModule.filename)
			bases.push(path.dirname(process.mainModule.filename));
		bases.push(process.cwd());
		for (var i = 0; i < bases.length; i++) {
			var candidates = [
				path.resolve(bases[i], 'floorplan_templates.js'),
				path.resolve(bases[i], '../htdocs/luci-static/resources/zmesh/floorplan_templates.js'),
				path.resolve(bases[i], 'htdocs/luci-static/resources/zmesh/floorplan_templates.js'),
				path.resolve(bases[i], 'package/fxfall/zmesh/luci-app-zmesh/htdocs/luci-static/resources/zmesh/floorplan_templates.js')
			];
			for (var j = 0; j < candidates.length; j++) {
				if (!fs.existsSync(candidates[j]))
					continue;
				var tplSrc = fs.readFileSync(candidates[j], 'utf8');
				return new Function(tplSrc.replace(/^\s*['"]use strict['"];?/, ''))();
			}
		}
	} catch (e) {
		return null;
	}
	return null;
}

var TEMPLATE_MODULE = (typeof floorplan_templates !== 'undefined' && floorplan_templates &&
	Array.isArray(floorplan_templates.TEMPLATES)) ? floorplan_templates : loadNodeTemplateModule();
var TEMPLATES = (TEMPLATE_MODULE && Array.isArray(TEMPLATE_MODULE.TEMPLATES)) ? TEMPLATE_MODULE.TEMPLATES : [];
var TEMPLATE_CATEGORIES = (TEMPLATE_MODULE && Array.isArray(TEMPLATE_MODULE.TEMPLATE_CATEGORIES)) ?
	TEMPLATE_MODULE.TEMPLATE_CATEGORIES : [];

function listTemplateCategories() {
	return TEMPLATE_CATEGORIES.slice();
}

/* In-memory mirror backed by router-side /etc/zmesh/topology_ui.json (no localStorage). */
var MEM_STORE = {};
var PENDING_SET = {};
var PENDING_DEL = {};
var FLUSH_SCHEDULED = false;
var SAVING_COUNT = 0;
var PERSIST_FN = null;
var FLUSH_IN_FLIGHT = false;
var FLUSH_RETRY_COUNT = 0;
var FLUSH_RETRY_TIMER = null;
var FLUSH_MAX_RETRIES = 3;
var FLUSH_RETRY_DELAY_MS = 2000;

function clearRetryTimer() {
	if (FLUSH_RETRY_TIMER !== null) {
		clearTimeout(FLUSH_RETRY_TIMER);
		FLUSH_RETRY_TIMER = null;
	}
}

function setPersistHandler(fn) {
	clearRetryTimer();
	FLUSH_RETRY_COUNT = 0;
	PERSIST_FN = (typeof fn === 'function') ? fn : null;
	if (PERSIST_FN && (Object.keys(PENDING_SET).length || Object.keys(PENDING_DEL).length))
		scheduleFlush();
}

function hasPendingPersist() {
	return SAVING_COUNT > 0 || Object.keys(PENDING_SET).length > 0 || Object.keys(PENDING_DEL).length > 0;
}

function hydrateStore(obj) {
	if (!obj || typeof obj !== 'object' || Array.isArray(obj))
		return;
	var next = {};
	Object.keys(obj).forEach(function(k) {
		if (typeof obj[k] === 'string' && ALLOWED_STORE_KEYS[k])
			next[k] = obj[k];
	});
	MEM_STORE = next;
}

function onPersistBatchFailed(batchSet, batchDel) {
	/* Merge failed entries back without clobbering newer user writes made
	 * while the RPC was in flight, and never resurrect deleted keys. */
	Object.keys(batchSet).forEach(function(k) {
		if (Object.prototype.hasOwnProperty.call(PENDING_SET, k))
			return;
		if (Object.prototype.hasOwnProperty.call(PENDING_DEL, k))
			return;
		PENDING_SET[k] = batchSet[k];
	});
	batchDel.forEach(function(k) {
		if (Object.prototype.hasOwnProperty.call(PENDING_SET, k) ||
			Object.prototype.hasOwnProperty.call(PENDING_DEL, k))
			return;
		PENDING_DEL[k] = true;
	});
	if (!Object.keys(PENDING_SET).length && !Object.keys(PENDING_DEL).length)
		return;
	if (PERSIST_FN && FLUSH_RETRY_COUNT < FLUSH_MAX_RETRIES && FLUSH_RETRY_TIMER === null) {
		FLUSH_RETRY_COUNT++;
		FLUSH_RETRY_TIMER = setTimeout(function() {
			FLUSH_RETRY_TIMER = null;
			scheduleFlush();
		}, FLUSH_RETRY_DELAY_MS);
		if (FLUSH_RETRY_TIMER && typeof FLUSH_RETRY_TIMER.unref === 'function')
			FLUSH_RETRY_TIMER.unref();
	}
	/* Once retries are exhausted the failed entries stay in PENDING_SET /
	 * PENDING_DEL; the next storeSet/storeRemove schedules a fresh flush. */
}

function flushPersist() {
	FLUSH_SCHEDULED = false;
	if (!PERSIST_FN || FLUSH_IN_FLIGHT)
		return;
	var setKeys = Object.keys(PENDING_SET);
	var delKeys = Object.keys(PENDING_DEL);
	if (!setKeys.length && !delKeys.length) {
		clearRetryTimer();
		FLUSH_RETRY_COUNT = 0;
		return;
	}
	var patch = { set: {}, remove: delKeys.slice() };
	setKeys.forEach(function(k) {
		patch.set[k] = PENDING_SET[k];
	});
	FLUSH_IN_FLIGHT = true;
	SAVING_COUNT++;
	Promise.resolve().then(function() {
		return PERSIST_FN(patch);
	}).then(function(res) {
		FLUSH_IN_FLIGHT = false;
		SAVING_COUNT = Math.max(0, SAVING_COUNT - 1);
		if (res && res.ok === false) {
			onPersistBatchFailed(patch.set, patch.remove);
			return;
		}
		Object.keys(patch.set).forEach(function(k) {
			if (Object.prototype.hasOwnProperty.call(PENDING_SET, k) && PENDING_SET[k] === patch.set[k])
				delete PENDING_SET[k];
		});
		patch.remove.forEach(function(k) {
			if (!Object.prototype.hasOwnProperty.call(PENDING_SET, k))
				delete PENDING_DEL[k];
		});
		clearRetryTimer();
		FLUSH_RETRY_COUNT = 0;
		if (Object.keys(PENDING_SET).length || Object.keys(PENDING_DEL).length)
			scheduleFlush();
	}, function() {
		FLUSH_IN_FLIGHT = false;
		SAVING_COUNT = Math.max(0, SAVING_COUNT - 1);
		onPersistBatchFailed(patch.set, patch.remove);
	});
}

function scheduleFlush() {
	if (FLUSH_SCHEDULED || FLUSH_IN_FLIGHT || !PERSIST_FN)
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
	'zmesh.fp.coverage.v1': true,
	'zmesh.fp.floors.v1': true
};

function storeGet(key) {
	return Object.prototype.hasOwnProperty.call(MEM_STORE, key) ? MEM_STORE[key] : null;
}

function storeSet(key, val) {
	if (!ALLOWED_STORE_KEYS[key] || typeof val !== 'string')
		return false;
	var s = String(val);
	clearRetryTimer();
	FLUSH_RETRY_COUNT = 0;
	MEM_STORE[key] = s;
	delete PENDING_DEL[key];
	PENDING_SET[key] = s;
	scheduleFlush();
	return true;
}

function storeRemove(key) {
	if (!ALLOWED_STORE_KEYS[key])
		return;
	clearRetryTimer();
	FLUSH_RETRY_COUNT = 0;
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
	pushPlanUndo();
	var planId = validPlanIdOrDefault(id);
	/* In a multi-floor layout the floor list also drives switching and import. */
	if (storeGet(FLOORS_KEY)) {
		UNDO_SUPPRESS++;
		try {
			updateFloor(getActiveFloorIndex(), { planId: planId });
		} finally {
			UNDO_SUPPRESS--;
		}
	} else {
		storeSet(PLAN_KEY, planId);
	}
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
	var w = Number(imgW), h = Number(imgH);
	var aspect = (isFinite(w) && w > 0 && isFinite(h) && h > 0) ? clampNum(h / w, 0.3, 2.0) : (720 / 1000);
	var cleanName = String(name || 'Custom Floor Plan')
		.replace(/[\u0000-\u001f\u007f\u200b-\u200f\u202a-\u202e\u2066-\u2069\ufeff]/g, '')
		.trim()
		.slice(0, 80) || 'Custom Floor Plan';
	var payload = JSON.stringify({ dataUrl: clean, name: cleanName, aspect: aspect });
	if (payload.length > 650000)
		throw new Error(_('Could not save the floor plan: image is too large for router storage. Try a smaller image.'));
	pushPlanUndo();
	storeSet(CUSTOM_KEY, payload);
	UNDO_SUPPRESS++;
	try {
		setPlanId('custom');
		clearDevicePositions('custom');
		resetPlanEdits('custom', false);
	} finally {
		UNDO_SUPPRESS--;
	}
	return getCustomPlan();
}

function clearCustomPlan() {
	pushPlanUndo();
	UNDO_SUPPRESS++;
	try {
		storeRemove(CUSTOM_KEY);
		/* Drop stale bindings before a different image is uploaded. */
		if (storeGet(FLOORS_KEY))
			saveFloors(listFloors());
		if (storeGet(PLAN_KEY) === 'custom')
			storeSet(PLAN_KEY, DEFAULT_TEMPLATE_ID);
		clearDevicePositions('custom');
		resetPlanEdits('custom', false);
	} finally {
		UNDO_SUPPRESS--;
	}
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

/* Keys that must never be written via plain object assignment: assigning to
 * __proto__ on a normal object mutates its prototype instead of storing a key. */
function isUnsafeKey(k) {
	return k === '__proto__' || k === 'constructor' || k === 'prototype';
}

function sanitizePositionMap(map) {
	var out = {};
	if (!map || typeof map !== 'object' || Array.isArray(map))
		return out;
	Object.keys(map).slice(0, 512).forEach(function(k) {
		var ks = String(k);
		if (isUnsafeKey(k) || ks.length > 96 || /[\u0000-\u001f\u007f\u200b-\u200f\u202a-\u202e\u2066-\u2069\ufeff]/.test(ks))
			return;
		var p = map[k];
		if (p && isFinite(Number(p.x)) && isFinite(Number(p.y))) {
			var x = Number(p.x), y = Number(p.y);
			if (x >= 0 && x <= 1 && y >= 0 && y <= 1)
				out[k] = p.auto === true ? { x: x, y: y, auto: true } : { x: x, y: y };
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

/* ---- Anti-bomb pixel guard and bounded JPEG compression ---------------- */
var IMAGE_MAX_SIDE_PX = 12000;
var IMAGE_MAX_TOTAL_PX = 40000000;
var IMPORT_IMAGE_TARGET_LEN = 620000;
var IMAGE_PIXEL_LIMIT_MSG = '图片尺寸过大，宽或高不能超过 12000 像素，总像素不能超过 4000 万';
var IMAGE_TOO_BIG_MSG = '图片过大，压缩后仍超出大小限制，请选择更小的图片';
var B64_CHARS = 'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/';

function isImageSizeWithinLimits(w, h) {
	w = Number(w);
	h = Number(h);
	return isFinite(w) && isFinite(h) && w > 0 && h > 0 &&
		w <= IMAGE_MAX_SIDE_PX && h <= IMAGE_MAX_SIDE_PX && (w * h) <= IMAGE_MAX_TOTAL_PX;
}

function decodeBase64Prefix(b64, maxBytes) {
	var out = [], acc = 0, bits = 0;
	for (var i = 0; i < b64.length && out.length < maxBytes; i++) {
		var ch = b64.charAt(i);
		if (ch === '=')
			break;
		var v = B64_CHARS.indexOf(ch);
		if (v < 0)
			continue;
		acc = (acc << 6) | v;
		bits += 6;
		if (bits >= 8) {
			bits -= 8;
			out.push((acc >>> bits) & 0xff);
			acc = acc & ((1 << bits) - 1);
		}
	}
	return out;
}

function readU16BE(b, o) {
	return b[o] * 256 + b[o + 1];
}
function readU32BE(b, o) {
	return ((b[o] << 24) | (b[o + 1] << 16) | (b[o + 2] << 8) | b[o + 3]) >>> 0;
}

/* Read intrinsic width/height straight from image header bytes without
 * decoding pixels, so oversized decompression bombs can be rejected before
 * creating an Image bitmap or drawing to canvas. */
function parseImageDimensions(dataUrl) {
	var s = String(dataUrl || '');
	var comma = s.indexOf(',');
	if (comma < 0 || !/^data:image\//i.test(s.slice(0, comma)))
		return null;
	var b = decodeBase64Prefix(s.slice(comma + 1), 65536);
	if (b.length < 10)
		return null;
	var w = 0, h = 0;
	if (b.length >= 24 && b[0] === 0x89 && b[1] === 0x50 && b[2] === 0x4e && b[3] === 0x47) {
		w = readU32BE(b, 16);
		h = readU32BE(b, 20);
	} else if (b[0] === 0x47 && b[1] === 0x49 && b[2] === 0x46 && b[3] === 0x38) {
		w = b[6] + b[7] * 256;
		h = b[8] + b[9] * 256;
	} else if (b[0] === 0xff && b[1] === 0xd8) {
		var pos = 2;
		while (pos + 8 < b.length) {
			if (b[pos] !== 0xff) { pos++; continue; }
			var m = b[pos + 1];
			if (m === 0xff) { pos++; continue; }
			if (m === 0x01 || (m >= 0xd0 && m <= 0xd7)) { pos += 2; continue; }
			var len = readU16BE(b, pos + 2);
			if (len < 2) break;
			if (m >= 0xc0 && m <= 0xcf && m !== 0xc4 && m !== 0xc8 && m !== 0xcc) {
				h = readU16BE(b, pos + 5);
				w = readU16BE(b, pos + 7);
				break;
			}
			pos += 2 + len;
		}
	} else if (b.length >= 30 && b[0] === 0x52 && b[1] === 0x49 && b[2] === 0x46 && b[3] === 0x46 &&
		b[8] === 0x57 && b[9] === 0x45 && b[10] === 0x42 && b[11] === 0x50) {
		var tag = String.fromCharCode(b[12], b[13], b[14], b[15]);
		if (tag === 'VP8X') {
			w = 1 + b[24] + b[25] * 256 + b[26] * 65536;
			h = 1 + b[27] + b[28] * 256 + b[29] * 65536;
		} else if (tag === 'VP8 ' && b[23] === 0x9d && b[24] === 0x01 && b[25] === 0x2a) {
			w = (b[26] | (b[27] << 8)) & 0x3fff;
			h = (b[28] | (b[29] << 8)) & 0x3fff;
		} else if (tag === 'VP8L' && b[20] === 0x2f) {
			var bits = (b[21] | (b[22] << 8) | (b[23] << 16) | (b[24] << 24)) >>> 0;
			w = (bits & 0x3fff) + 1;
			h = ((bits >>> 14) & 0x3fff) + 1;
		}
	}
	if (!(w > 0 && h > 0))
		return null;
	return { width: w, height: h };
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
		var hdr = parseImageDimensions(dataUrl);
		if (hdr && !isImageSizeWithinLimits(hdr.width, hdr.height))
			throw new Error(IMAGE_PIXEL_LIMIT_MSG);
		return loadImage(dataUrl);
	}).then(function(img) {
		var w = Number(img.naturalWidth || img.width || 0);
		var h = Number(img.naturalHeight || img.height || 0);
		if (!(w > 0 && h > 0)) {
			img.src = '';
			throw new Error(_('The selected image has no usable dimensions.'));
		}
		/* Re-check decoded dimensions before drawImage/toDataURL even if the
		 * container header was absent or disagreed with the decoded bitmap. */
		if (!isImageSizeWithinLimits(w, h)) {
			img.onload = null;
			img.onerror = null;
			img.src = '';
			throw new Error(IMAGE_PIXEL_LIMIT_MSG);
		}
		img.onload = null;
		img.onerror = null;
		var dim = Math.max(w, h);
		var limit = Number(maxDim) > 0 ? Number(maxDim) : 1600;
		if (dim > limit)
			dim = limit;
		var q = 0.78;
		var url = '';
		/* Reuse one canvas across all rounds (max 6 encodes). */
		var canvas = document.createElement('canvas');
		var ctx = canvas.getContext('2d');
		if (!ctx)
			throw new Error(_('Canvas rendering is not available in this browser.'));
		for (var attempt = 0; attempt < 6; attempt++) {
			var scale = dim / Math.max(w, h);
			var cw = Math.max(1, Math.round(w * scale));
			var ch = Math.max(1, Math.round(h * scale));
			canvas.width = cw;
			canvas.height = ch;
			ctx.fillStyle = '#ffffff';
			ctx.fillRect(0, 0, cw, ch);
			ctx.drawImage(img, 0, 0, cw, ch);
			url = canvas.toDataURL('image/jpeg', q);
			if (url.length <= IMPORT_IMAGE_TARGET_LEN)
				break;
			dim = Math.max(800, Math.round(dim * 0.78));
			q = Math.max(0.35, Math.round((q - 0.08) * 100) / 100);
		}
		if (!url || url.length > IMPORT_IMAGE_TARGET_LEN)
			throw new Error(IMAGE_TOO_BIG_MSG);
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

/* ---- Two-point scale calibration ------------------------------------- */
/* A user calibration (two clicks + the real distance between them) overrides
 * the template-derived pixels-per-metre ratio. It is stored per plan inside
 * the edits store under plan.calib = { ppm } so it survives room saves and
 * configuration exports (whitelisted in sanitizeExportedEdits). */
var CALIB_MIN_PPM = 0.05;
var CALIB_MAX_PPM = 5000;

function getPlanCalib(planId) {
	var all = loadEdits();
	var entry = all[String(planId || getPlanId())];
	if (entry && entry.calib) {
		var ppm = Number(entry.calib.ppm);
		if (isFinite(ppm) && ppm > 0)
			return { ppm: ppm };
	}
	return null;
}

function setPlanCalibration(plan, p1, p2, meters) {
	var pid = String(typeof plan === 'string' ? plan :
		(((plan && plan.template && plan.template.id) || (plan && plan.id)) || getPlanId()));
	var m = Number(meters);
	if (!p1 || !p2 || !isFinite(Number(p1.x)) || !isFinite(Number(p1.y)) ||
		!isFinite(Number(p2.x)) || !isFinite(Number(p2.y)) ||
		!isFinite(m) || m <= 0)
		return null;
	var dx = Number(p2.x) - Number(p1.x);
	var dy = Number(p2.y) - Number(p1.y);
	var dist = Math.sqrt(dx * dx + dy * dy);
	if (!(dist > 0))
		return null;
	var ppm = Math.round((dist / m) * 10000) / 10000;
	if (!isFinite(ppm) || ppm < CALIB_MIN_PPM || ppm > CALIB_MAX_PPM)
		return null;
	pushPlanUndo();
	var all = loadEdits();
	var entry = all[pid];
	if (!entry || !Array.isArray(entry.rooms))
		entry = { rooms: [] };
	entry.calib = { ppm: ppm };
	all[pid] = entry;
	if (!storeSet(EDIT_KEY, JSON.stringify(all)))
		return null;
	return getPlanCalib(pid);
}

function clearPlanCalibration(planId) {
	var pid = String(planId || getPlanId());
	var all = loadEdits();
	var entry = all[pid];
	if (!entry || !entry.calib)
		return false;
	pushPlanUndo();
	delete entry.calib;
	if (Array.isArray(entry.rooms) && entry.rooms.length)
		all[pid] = { rooms: entry.rooms };
	else
		delete all[pid];
	storeSet(EDIT_KEY, JSON.stringify(all));
	return true;
}

/* Pixels-per-metre actually in effect: a user calibration wins over the
 * template-derived ratio. Every area / dimension conversion consumes this. */
function getEffectivePpm(plan) {
	var tpl = (plan && plan.template) ? plan.template : (plan || {});
	var pid = String((tpl && tpl.id) || (plan && plan.id) || '');
	var calib = pid ? getPlanCalib(pid) : null;
	if (calib)
		return calib.ppm;
	return templatePpm(tpl);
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

function resetPlanEdits(planId, keepCalib) {
	pushPlanUndo();
	var all = loadEdits();
	var pid = String(planId || getPlanId());
	if (!Object.prototype.hasOwnProperty.call(all, pid))
		return;
	/* Scale calibration describes the plan image itself, so "restore default
	 * layout" keeps it unless the caller is replacing the whole plan. */
	var calib = (keepCalib !== false) ? getPlanCalib(pid) : null;
	if (calib) {
		all[pid] = { rooms: [], calib: calib };
		storeSet(EDIT_KEY, JSON.stringify(all));
	} else {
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
	if (r && VALID_ZONES[r.zone])
		out.zone = r.zone;
	if (r && VALID_WALL_MATERIALS[r.wallMaterial])
		out.wallMaterial = r.wallMaterial;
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
	var ppm = getEffectivePpm(tpl);
	return tpl.rooms.map(function(rm) {
		var res = {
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
		if (VALID_ZONES[rm.zone])
			res.zone = rm.zone;
		if (VALID_WALL_MATERIALS[rm.wallMaterial])
			res.wallMaterial = rm.wallMaterial;
		return res;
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
	pushPlanUndo();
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
				if (pos.auto)
					remappedPos[k].auto = true;
			} else {
				remappedPos[k] = pos;
			}
		});
	}
	var all = loadEdits();
	var prevCalib = getPlanCalib(pid);
	all[pid] = { rooms: clean };
	if (prevCalib)
		all[pid].calib = { ppm: prevCalib.ppm };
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
	if (patch.wallMaterial !== undefined) {
		if (patch.wallMaterial && VALID_WALL_MATERIALS[patch.wallMaterial])
			rm.wallMaterial = patch.wallMaterial;
		else
			delete rm.wallMaterial;
	}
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
		var out = {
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
		if (VALID_ZONES[r.zone])
			out.zone = r.zone;
		if (VALID_WALL_MATERIALS[r.wallMaterial])
			out.wallMaterial = r.wallMaterial;
		return out;
	});
}

function roomAreaM2(tpl, rm) {
	if (rm && isFinite(Number(rm.areaM2)) && Number(rm.areaM2) > 0)
		return Number(rm.areaM2);
	var ppm = getEffectivePpm(tpl || { outer: [], area: 1, id: '' });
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

/* Room-kind hue preferences for the 8-tone Morandi palette (indices into
 * --zmesh-fp-tint0..7). Neighbouring rooms sharing a wall never reuse the same
 * tone, and the preferred hue of the room type is used as tie-breaker. */
var KIND_TONE = {
	living: 0, dining: 0, bed: 1, bath: 6, kitchen: 7, study: 2,
	balcony: 4, entry: 5, stairs: 5,
	yard: 2, gate: 6, annex: 1, corridor: 7
};
var NEW_ROOM_KINDS = { yard: 1, gate: 1, annex: 1, corridor: 1 };
var VALID_ZONES = { indoor: 1, semi: 1, outdoor: 1 };
var VALID_WALL_MATERIALS = { concrete: 1, brick: 1, wood: 1, glass: 1, lowe: 1 };

function roomZoneOf(rm) {
	if (rm && VALID_ZONES[rm.zone])
		return rm.zone;
	if (rm && rm.kind === 'balcony')
		return 'semi';
	if (rm && rm.kind === 'yard')
		return 'outdoor';
	return 'indoor';
}

function roomKindClass(rm) {
	return (rm && NEW_ROOM_KINDS[rm.kind]) ? (' zmesh-fp-kind-' + rm.kind) : '';
}

function assignRoomTones(rooms) {
	var list = Array.isArray(rooms) ? rooms : [];
	var n = list.length;
	var tones = new Array(n);
	for (var t0 = 0; t0 < n; t0++)
		tones[t0] = -1;
	/* Adjacency from wall sharing only (point contact does not count). */
	var adj = new Array(n);
	for (var i0 = 0; i0 < n; i0++) {
		adj[i0] = [];
		for (var j0 = 0; j0 < n; j0++) {
			if (i0 !== j0 && list[i0] && list[j0] && roomsShareWall(list[i0], list[j0]))
				adj[i0].push(j0);
		}
	}
	/* DSATUR greedy colouring: colour the most constrained room (highest
	 * number of distinct colours among already-coloured neighbours, then
	 * highest wall degree) next.  A corridor touching many rooms is coloured
	 * early instead of last, so its neighbours avoid its tone. */
	var satCount = new Array(n);
	var satDeg = new Array(n);
	for (var s0 = 0; s0 < n; s0++) {
		satCount[s0] = {};
		satDeg[s0] = 0;
	}
	for (var step = 0; step < n; step++) {
		var u = -1, bestSat = -1, bestDeg = -1, bestArea = -1;
		for (var c = 0; c < n; c++) {
			if (tones[c] !== -1)
				continue;
			var area = (Number(list[c] && list[c].w) || 0) * (Number(list[c] && list[c].h) || 0);
			if (u === -1 || satDeg[c] > bestSat ||
				(satDeg[c] === bestSat && adj[c].length > bestDeg) ||
				(satDeg[c] === bestSat && adj[c].length === bestDeg && area > bestArea)) {
				u = c;
				bestSat = satDeg[c];
				bestDeg = adj[c].length;
				bestArea = area;
			}
		}
		var rm = list[u];
		var pref = KIND_TONE[rm && rm.kind] != null ? KIND_TONE[rm.kind] : (u % 8);
		var pick = -1, bestCost = 1e9;
		for (var k = 0; k < 8; k++) {
			var cand = (pref + k) % 8;
			var cost = satCount[u][cand] || 0;
			if (cost === 0) {
				pick = cand;
				break;
			}
			if (cost < bestCost) {
				bestCost = cost;
				pick = cand;
			}
		}
		tones[u] = pick;
		adj[u].forEach(function(v) {
			if (tones[v] !== -1)
				return;
			if (!Object.prototype.hasOwnProperty.call(satCount[v], pick)) {
				satCount[v][pick] = 0;
				satDeg[v]++;
			}
			satCount[v][pick]++;
		});
	}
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
	} else if (rm.kind === 'yard') {
		/* Courtyard ground: garden beds and a few planting markers. */
		var bedW = Math.min(w * 0.32, 140), bedH = Math.min(h * 0.24, 80);
		out.push(svgNode('rect', { 'class': 'zmesh-fp-furn-soft', x: round1(x + 18), y: round1(y + 18), width: round1(bedW), height: round1(bedH), rx: 10 }));
		out.push(svgNode('rect', { 'class': 'zmesh-fp-furn-soft', x: round1(x + w - bedW - 18), y: round1(y + h - bedH - 18), width: round1(bedW), height: round1(bedH), rx: 10 }));
		out.push(svgNode('circle', { 'class': 'zmesh-fp-furn-soft', cx: round1(x + w * 0.5), cy: round1(y + h * 0.5), r: 12 }));
	} else if (rm.kind === 'gate') {
		/* Gatehouse: two jambs flanking a doorway opening. */
		var jambW = Math.min(22, w * 0.14);
		out.push(svgNode('rect', { 'class': 'zmesh-fp-furn', x: round1(x + w / 2 - 38 - jambW), y: round1(y + h - 30), width: round1(jambW), height: 20, rx: 4 }));
		out.push(svgNode('rect', { 'class': 'zmesh-fp-furn', x: round1(x + w / 2 + 38), y: round1(y + h - 30), width: round1(jambW), height: 20, rx: 4 }));
		out.push(svgNode('line', { 'class': 'zmesh-fp-furn-line', x1: round1(x + w / 2 - 38), y1: round1(y + h - 20), x2: round1(x + w / 2 + 38), y2: round1(y + h - 20) }));
	} else if (rm.kind === 'annex') {
		out.push(svgNode('rect', { 'class': 'zmesh-fp-furn', x: round1(x + 16), y: round1(y + 16), width: round1(Math.min(110, w * 0.44)), height: 24, rx: 6 }));
	} else if (rm.kind === 'corridor') {
		out.push(svgNode('line', {
			'class': 'zmesh-fp-furn-line',
			x1: round1(x + 16), y1: round1(y + h / 2), x2: round1(x + w - 16), y2: round1(y + h / 2),
			'stroke-dasharray': '6 8'
		}));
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
	if (w < 40 || h < 32)
		return;
	var inset = Math.min(FLOOR_CORRIDOR_INSET, Math.min(w, h) * 0.12);
	var maxW = Math.max(24, w - inset * 2 - 8);
	var fontSize = (w < 90 || h < 68) ? 11 : ((w < 140 || h < 100) ? 13 : ((w < 210 || h < 135) ? 15 : 17.5));
	var areaFont = Math.round(Math.max(9.5, Math.min(12, fontSize * 0.68)) * 10) / 10;
	var showArea = (h >= fontSize + areaFont + 56);
	var name = roomDisplayName(rm) || _('Room');
	var nameTxt = fitLabelText(name, maxW, fontSize);
	var areaTxt = formatRoomArea(roomAreaM2(tpl, rm)) + ' m²';
	var cx = round1(rm.x + w / 2);
	var nameY = showArea ? (rm.y + h * 0.52) : (rm.y + h * 0.52 + fontSize * 0.32);
	var labelW = Math.min(maxW, textWidthApprox(nameTxt, fontSize)) + 22;
	var chipH = showArea ? (fontSize + areaFont + 16) : (fontSize + 11);
	var chipTop = round1(nameY - fontSize * 0.92 - 5);
	var group = svgNode('g', {
		'class': 'zmesh-fp-label-group',
		'data-room-id': rm.id,
		'data-anchor-x': cx,
		'data-anchor-y': round1(chipTop + chipH / 2),
		'data-origin-x': cx,
		'data-origin-y': round1(chipTop + chipH / 2)
	}, [
		svgNode('rect', {
			'class': 'zmesh-fp-label-chip',
			'data-room-id': rm.id,
			x: round1(cx - labelW / 2),
			y: chipTop,
			width: round1(labelW),
			height: round1(chipH),
			rx: Math.min(11, chipH / 2),
			'pointer-events': 'none'
		}),
		svgNode('text', {
			'class': 'zmesh-fp-label',
			'data-room-id': rm.id,
			'x': cx,
			'y': round1(nameY),
			'text-anchor': 'middle',
			'font-size': round1(fontSize)
		}, [ nameTxt ])
	]);
	if (showArea) {
		group.appendChild(svgNode('text', {
			'class': 'zmesh-fp-area',
			'data-room-id': rm.id,
			'x': cx,
			'y': round1(nameY + areaFont + 5),
			'text-anchor': 'middle',
			'font-size': round1(areaFont)
		}, [ areaTxt ]));
	}
	out.push(group);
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
		var inset = Math.min(FLOOR_CORRIDOR_INSET, Math.min(rm.w, rm.h) * 0.12);
		out.push(svgNode('rect', {
			'class': 'zmesh-fp-roomfill' + roomKindClass(rm) + ' zmesh-fp-tone' + tones[i],
			x: round1(rm.x + inset), y: round1(rm.y + inset),
			width: round1(Math.max(8, rm.w - inset * 2)),
			height: round1(Math.max(8, rm.h - inset * 2)),
			rx: 12,
			'data-room-id': rm.id,
			'data-kind': rm.kind || 'room',
			'data-zone': roomZoneOf(rm)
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

/* ---- View style: 3D isometric vs 2D flat -------------------------------- */
var VIEW3D_KEY = 'zmesh.fp.view3d.v1';
function getView3D() {
	try {
		var v = window.localStorage.getItem(VIEW3D_KEY);
		return v === null ? true : v === '1';
	} catch (e) {
		return true;
	}
}
function setView3D(on) {
	try {
		window.localStorage.setItem(VIEW3D_KEY, on ? '1' : '0');
		return true;
	} catch (e) {
		return false;
	}
}

/* CAD-style orbit camera parameters (yaw azimuth, pitch elevation, zoom, pan).
 * The orbit projection rotates the plan by yaw and squashes it vertically by
 * tan(pitch); at yaw=45 / pitch=30 / zoom=1 / pan=0 it reduces EXACTLY to the
 * classic 30-degree isometric map below, so entering the camera (e.g. the
 * first zoom click after a reset) is a continuous pure scale with no jump. */
var VIEW3D_CAM_KEY = 'zmesh.fp.view3d.camera.v2';
var VIEW3D_CAM_LEGACY_KEY = 'zmesh.fp.view3d.camera.v1';
var VIEW3D_CAM_DEFAULT_PLAN = '_default';
var CAM_MIN_PITCH = 5, CAM_MAX_PITCH = 45, CAM_MIN_ZOOM = 0.4, CAM_MAX_ZOOM = 3;
var CAM_MAX_PAN = 900;
var CAM_DEFAULT = { yaw: 45, pitch: 30, zoom: 1, panX: 0, panY: 0 };
var VIEW3D_PRESETS = {
	iso: { yaw: 45, pitch: 30, zoom: 1, panX: 0, panY: 0 },
	top: { yaw: 45, pitch: 45, zoom: 1, panX: 0, panY: 0 },
	low: { yaw: 45, pitch: 10, zoom: 1, panX: 0, panY: 0 }
};

function normalizeView3DCamera(o) {
	if (!o || typeof o !== 'object')
		return null;
	var yaw = Number(o.yaw), pitch = Number(o.pitch), zoom = Number(o.zoom);
	var panX = (o.panX === undefined || o.panX === null) ? 0 : Number(o.panX);
	var panY = (o.panY === undefined || o.panY === null) ? 0 : Number(o.panY);
	if (!isFinite(yaw) || !isFinite(pitch) || !isFinite(zoom) ||
		!isFinite(panX) || !isFinite(panY))
		return null;
	return {
		yaw: ((yaw % 360) + 360) % 360,
		pitch: Math.max(CAM_MIN_PITCH, Math.min(CAM_MAX_PITCH, pitch)),
		zoom: Math.max(CAM_MIN_ZOOM, Math.min(CAM_MAX_ZOOM, zoom)),
		panX: Math.max(-CAM_MAX_PAN, Math.min(CAM_MAX_PAN, panX)),
		panY: Math.max(-CAM_MAX_PAN, Math.min(CAM_MAX_PAN, panY))
	};
}

function resolveView3DCameraPlanId(planId) {
	if (planId !== undefined && planId !== null && String(planId) !== '')
		return String(planId);
	try {
		var active = getActivePlan();
		if (active && active.id !== undefined && active.id !== null && String(active.id) !== '')
			return String(active.id);
	} catch (e) {}
	return VIEW3D_CAM_DEFAULT_PLAN;
}

function readView3DCameraStore() {
	try {
		var raw = window.localStorage.getItem(VIEW3D_CAM_KEY);
		if (!raw)
			return {};
		var obj = JSON.parse(raw);
		if (!obj || typeof obj !== 'object' || Array.isArray(obj))
			return null;
		return obj;
	} catch (e) {
		return null;
	}
}

function getView3DCamera(planId) {
	try {
		var pid = resolveView3DCameraPlanId(planId);
		var store = readView3DCameraStore();
		if (store === null)
			return null;
		if (Object.prototype.hasOwnProperty.call(store, pid))
			return normalizeView3DCamera(store[pid]);
		/* Legacy single-camera value: only used as a fallback for a plan that
		 * has no v2 entry yet; not migrated eagerly. */
		var rawLegacy = window.localStorage.getItem(VIEW3D_CAM_LEGACY_KEY);
		if (rawLegacy) {
			var legacy = JSON.parse(rawLegacy);
			if (legacy && typeof legacy === 'object' && !Array.isArray(legacy) &&
				typeof legacy.yaw === 'number' && isFinite(legacy.yaw))
				return normalizeView3DCamera(legacy);
		}
		return null;
	} catch (e) {
		return null;
	}
}

function setView3DCamera(cam, planId) {
	if (!cam || typeof cam !== 'object')
		return false;
	var pid = resolveView3DCameraPlanId(planId);
	var cur = getView3DCamera(pid) || CAM_DEFAULT;
	var next = normalizeView3DCamera({
		yaw: (cam.yaw === undefined || cam.yaw === null) ? cur.yaw : cam.yaw,
		pitch: (cam.pitch === undefined || cam.pitch === null) ? cur.pitch : cam.pitch,
		zoom: (cam.zoom === undefined || cam.zoom === null) ? cur.zoom : cam.zoom,
		panX: (cam.panX === undefined || cam.panX === null) ? cur.panX : cam.panX,
		panY: (cam.panY === undefined || cam.panY === null) ? cur.panY : cam.panY
	});
	if (!next)
		return false;
	var store = readView3DCameraStore();
	if (store === null)
		store = {};
	store[pid] = next;
	try {
		window.localStorage.setItem(VIEW3D_CAM_KEY, JSON.stringify(store));
		return true;
	} catch (e) {
		return false;
	}
}

function resetView3DCamera(planId) {
	try {
		var pid = resolveView3DCameraPlanId(planId);
		var store = readView3DCameraStore();
		if (store === null) {
			window.localStorage.removeItem(VIEW3D_CAM_KEY);
		} else if (Object.prototype.hasOwnProperty.call(store, pid)) {
			delete store[pid];
			if (Object.keys(store).length)
				window.localStorage.setItem(VIEW3D_CAM_KEY, JSON.stringify(store));
			else
				window.localStorage.removeItem(VIEW3D_CAM_KEY);
		}
		/* The legacy value may have been serving this plan as a fallback. */
		window.localStorage.removeItem(VIEW3D_CAM_LEGACY_KEY);
		return true;
	} catch (e) {
		return false;
	}
}

function listView3DPresets() {
	return Object.keys(VIEW3D_PRESETS).map(function(id) {
		var p = VIEW3D_PRESETS[id];
		return { id: id, yaw: p.yaw, pitch: p.pitch, zoom: p.zoom, panX: p.panX, panY: p.panY };
	});
}

function applyView3DPreset(name, planId) {
	if (!name || !Object.prototype.hasOwnProperty.call(VIEW3D_PRESETS, name))
		return false;
	var next = normalizeView3DCamera(VIEW3D_PRESETS[name]);
	if (!next)
		return false;
	return setView3DCamera(next, planId);
}

function defaultIsoMatrix(plan, scale, wallH) {
	var W = Number(plan && plan.width) || 1000, H = Number(plan && plan.height) || 680;
	var c30 = 0.8660254, s30 = 0.5;
	var vSpan = (W + H) * s30;
	return {
		a: c30 * scale, b: s30 * scale,
		c: -c30 * scale, d: s30 * scale,
		e: W / 2 - ((W - H) * c30 * 0.5) * scale,
		f: Math.max(wallH + 14, (H - vSpan * scale) * 0.5 + wallH * 0.35),
		wallH: wallH
	};
}

/* Axonometric linear map from plan pixels to screen pixels, driven by the
 * optional orbit camera; falls back to the classic fixed 30-degree map. Fit is
 * solved at zoom=1 so zoom scales the projection linearly and predictably. */
function computeIsoMatrix(plan, cam) {
	var W = Number(plan && plan.width) || 1000, H = Number(plan && plan.height) || 680;
	var c30 = 0.8660254, s30 = 0.5;
	var uSpan = (W + H) * c30, vSpan = (W + H) * s30;
	var wallH = 28;
	var scale = Math.min((W * 0.94) / uSpan, (H * 0.82) / vSpan);
	if (!cam)
		return defaultIsoMatrix(plan, scale, wallH);
	var isNeutral = !cam.panX && !cam.panY && cam.zoom === 1 &&
		Math.abs(cam.yaw - CAM_DEFAULT.yaw) < 1e-9 &&
		Math.abs(cam.pitch - CAM_DEFAULT.pitch) < 1e-9;
	if (isNeutral) {
		var m0 = defaultIsoMatrix(plan, scale, wallH);
		m0.cam = cam;
		return m0;
	}
	var rad = Math.PI / 180;
	var rho = cam.yaw * rad;
	/* Vertical squash normalised so pitch=30 reproduces the classic s30/c30
	 * ratio exactly (upstream ships a rounded c30 constant). */
	var q = Math.tan(cam.pitch * rad) / Math.tan(30 * rad) * (s30 / c30);
	var cosr = Math.cos(rho), sinr = Math.sin(rho);
	var corners = [ [ 0, 0 ], [ W, 0 ], [ W, H ], [ 0, H ] ];
	function spanOf(k) {
		var minU = Infinity, maxU = -Infinity, minV = Infinity, maxV = -Infinity;
		for (var i = 0; i < corners.length; i++) {
			var u = k * (corners[i][0] * cosr - corners[i][1] * sinr);
			var v = k * q * (corners[i][0] * sinr + corners[i][1] * cosr);
			if (u < minU) minU = u;
			if (u > maxU) maxU = u;
			if (v < minV) minV = v;
			if (v > maxV) maxV = v;
		}
		return { minU: minU, maxU: maxU, minV: minV, maxV: maxV };
	}
	/* Fit solved at zoom=1 with the ACTUAL yaw/pitch so every angle fills the
	 * viewBox without overflowing; reduces to the upstream scale factor at the
	 * default azimuth. */
	var span1 = spanOf(Math.SQRT2 * c30 * scale);
	var fit = Math.min((W * 0.94) / Math.max(span1.maxU - span1.minU, 1),
		(H * 0.82) / Math.max(span1.maxV - span1.minV, 1), 1.35);
	var K = Math.SQRT2 * c30 * scale * fit * cam.zoom;
	var a = cosr * K, c = -sinr * K, b = sinr * K * q, d = cosr * K * q;
	var sp = spanOf(K);
	var minV = sp.minV, vCenterV = (sp.minV + sp.maxV) / 2;
	return {
		a: a, b: b, c: c, d: d,
		e: W / 2 - K * (W / 2 * cosr - H / 2 * sinr) + (cam.panX || 0),
		/* Anchor the projected plan centre at H/2 + wallH*0.35 (identical to the
		 * classic map when minV == 0), but never let the plan's top edge rise
		 * above the wall headroom. Anchoring on the PROJECTED centre keeps the
		 * floor plan on screen at every azimuth. */
		f: Math.max(wallH + 14 - minV, H / 2 + wallH * 0.35 - vCenterV) + (cam.panY || 0),
		/* Walls flatten extra beyond the classic pitch so a near top-down view
		 * reads as a floor layout instead of tall extrusions. */
		wallH: Math.max(6, Math.min(52, wallH * Math.cos(cam.pitch * rad) / c30 *
			(cam.pitch <= 30 ? 1 : Math.max(0.3, 1 - (cam.pitch - 30) / 25)))),
		cam: cam
	};
}

function isoMatrix(plan) {
	return computeIsoMatrix(plan, getView3DCamera());
}

function isoMatrixStr(m) {
	return 'matrix(' + [ m.a, m.b, m.c, m.d, m.e, m.f ].map(function(v) {
		return Math.round(v * 10000) / 10000;
	}).join(',') + ')';
}

function projectPoint(m, x, y, z) {
	return {
		x: m.a * x + m.c * y + m.e,
		y: m.b * x + m.d * y + m.f - (z || 0)
	};
}

/* Extruded cut-away walls in screen coordinates: back edges stand full height,
 * front edges stay low so room interiors and labels are never hidden. */
function buildIsoWalls(plan, m) {
	var g = svgNode('g', { 'class': 'zmesh-fp-iso-walls' });
	var rooms = Array.isArray(plan.rooms) ? plan.rooms : [];
	function insideOtherRoom(mx, my, selfIdx) {
		for (var q = 0; q < rooms.length; q++) {
			if (q === selfIdx)
				continue;
			var r = rooms[q];
			if (mx > r.x + 1.5 && mx < r.x + r.w - 1.5 && my > r.y + 1.5 && my < r.y + r.h - 1.5)
				return true;
		}
		return false;
	}
	function isEdgeShared(x0, y0, x1, y1) {
		/* Sides below are listed clockwise in screen coordinates, so the outward
		 * normal is (dy, -dx). An edge is shared only when another room lies on
		 * the OUTSIDE of this room along the whole sampled span. */
		var dx = x1 - x0, dy = y1 - y0, len = Math.hypot(dx, dy) || 1;
		var nx = dy / len, ny = -dx / len;
		for (var k = 1; k <= 5; k++) {
			var t = k / 6, bx = x0 + dx * t, by = y0 + dy * t;
			var px = bx + nx * 6, py = by + ny * 6;
			var hitOther = false;
			for (var q = 0; q < rooms.length; q++) {
				var r = rooms[q];
				if (mxInRoom(px, py, r)) { hitOther = true; break; }
			}
			if (!hitOther)
				return false;
		}
		return true;
	}
	function mxInRoom(px, py, r) {
		return px > r.x + 1.5 && px < r.x + r.w - 1.5 && py > r.y + 1.5 && py < r.y + r.h - 1.5;
	}
	function segMaterial(sd) {
		if (sd.matOverride)
			return sd.matOverride;
		if (sd.outer) return 'concrete';
		if (sd.kind === 'bath' || sd.kind === 'kitchen') return 'brick';
		if (sd.kind === 'balcony') return 'glass';
		return 'wood';
	}
	function thickness(mat) {
		return { concrete: 9, brick: 7, wood: 5, glass: 3.2, lowe: 3.6, metal: 5 }[mat] || 5;
	}
	function spansAroundDoor(x0, y0, x1, y1, u0, u1) {
		return [
			[ x0, y0, x0 + (x1 - x0) * u0, y0 + (y1 - y0) * u0 ],
			[ x0 + (x1 - x0) * u1, y0 + (y1 - y0) * u1, x1, y1 ]
		].filter(function(p) { return Math.hypot(p[2] - p[0], p[3] - p[1]) > 10; });
	}

	/* Collect exterior boundary edges only; interior partitions stay as clean
	 * floor colour separation so rooms are immediately legible. */
	var edges = [];
	var seen = Object.create(null);
	rooms.forEach(function(rm, idx) {
		var sides = [
			[ rm.x, rm.y, rm.x + rm.w, rm.y ],
			[ rm.x + rm.w, rm.y, rm.x + rm.w, rm.y + rm.h ],
			[ rm.x + rm.w, rm.y + rm.h, rm.x, rm.y + rm.h ],
			[ rm.x, rm.y + rm.h, rm.x, rm.y ]
		];
		sides.forEach(function(p) {
			var mx = (p[0] + p[2]) / 2, my = (p[1] + p[3]) / 2;
			if (insideOtherRoom(mx, my, idx) || isEdgeShared(p[0], p[1], p[2], p[3]))
				return;
			var k1 = Math.round(p[0]) + ',' + Math.round(p[1]) + '>' + Math.round(p[2]) + ',' + Math.round(p[3]);
			var k2 = Math.round(p[2]) + ',' + Math.round(p[3]) + '>' + Math.round(p[0]) + ',' + Math.round(p[1]);
			if (seen[k1] || seen[k2])
				return;
			seen[k1] = true;
			var mat = (rm.wallMaterial && VALID_WALL_MATERIALS[rm.wallMaterial]) ? rm.wallMaterial : 'concrete';
			/* Vary facade materials slightly along different outer faces for legibility:
			 * exterior load-bearing concrete by default; balcony-adjacent glass facades. */
			if (rm.kind === 'balcony')
				mat = 'glass';
			/* Courtyard / corridor rooms are open ground with no tall extrusion;
			 * gatehouses get a low wall with a doorway; annexes extrude normally. */
			var hFactor = 1;
			if (rm.kind === 'corridor')
				hFactor = 0;
			else if (rm.kind === 'yard')
				hFactor = 0.15;
			else if (rm.kind === 'gate')
				hFactor = 0.38;
			else if (rm.zone === 'outdoor')
				hFactor = 0.15;
			var emx = (p[0] + p[2]) / 2, emy = (p[1] + p[3]) / 2;
			edges.push({ x0: p[0], y0: p[1], x1: p[2], y1: p[3], mat: mat, hFactor: hFactor,
				sortY: p[1] + p[3], sortV: m.b * emx + m.d * emy, idx: idx });
		});
	});
	/* Paint back-to-front by PROJECTED screen depth so wall faces layer
	 * correctly at every orbit angle (plan-space y alone is only right at
	 * the default azimuth). Sorting happens per expanded door span, since
	 * the two spans of one edge can sit at different depths. */
	function poly(pts, cls) {
		return svgNode('polygon', { 'class': cls, 'points': pts.map(function(p) { return (Math.round(p.x * 10) / 10) + ',' + (Math.round(p.y * 10) / 10); }).join(' ') });
	}
	var hWall = m.wallH;
	var drawSpans = [];
	edges.forEach(function(e) {
		var h = hWall * (e.hFactor != null ? e.hFactor : 1);
		if (h < 1)
			return;
		spansAroundDoor(e.x0, e.y0, e.x1, e.y1, 0.42, 0.58).forEach(function(p) {
			drawSpans.push({ e: e, p: p, h: h,
				sortV: m.b * ((p[0] + p[2]) / 2) + m.d * ((p[1] + p[3]) / 2) });
		});
	});
	drawSpans.sort(function(a, b) { return a.sortV - b.sortV; });
	drawSpans.forEach(function(sp) {
		var e = sp.e, p = sp.p, h = sp.h;
		var t = thickness(e.mat);
		var ang = Math.atan2(e.y1 - e.y0, e.x1 - e.x0);
		var nx = -Math.sin(ang) * (t / 2), ny = Math.cos(ang) * (t / 2);
		var sx0 = p[0], sy0 = p[1], sx1 = p[2], sy1 = p[3];
		var a0 = projectPoint(m, sx0 - nx, sy0 - ny, 0), a1 = projectPoint(m, sx1 - nx, sy1 - ny, 0);
		var a0h = projectPoint(m, sx0 - nx, sy0 - ny, h), a1h = projectPoint(m, sx1 - nx, sy1 - ny, h);
		var b0 = projectPoint(m, sx0 + nx, sy0 + ny, 0), b1 = projectPoint(m, sx1 + nx, sy1 + ny, 0);
		var b0h = projectPoint(m, sx0 + nx, sy0 + ny, h), b1h = projectPoint(m, sx1 + nx, sy1 + ny, h);
		g.appendChild(svgNode('g', { 'class': 'zmesh-fp-iso-wall', 'data-mat': e.mat, 'data-h': round1(h) }, [
			poly([ a0h, a1h, b1h, b0h ], 'zmesh-fp-iso-wall-top'),
			poly([ a0, a1, a1h, a0h ], 'zmesh-fp-iso-wall-side'),
			poly([ b0, b1, b1h, b0h ], 'zmesh-fp-iso-wall-inner')
		]));
	});
	return g;
}

function buildBackgroundGroup(plan, opts) {
	var iso = !!(opts && opts.iso && plan && plan.kind !== 'custom');
	var g = svgNode('g', { 'class': 'zmesh-fp-art' });
	if (!plan)
		return g;
	var m = iso ? isoMatrix(plan) : null;
	var bx0 = 0, by0 = 0, bx1 = 0, by1 = 0;
	if (iso && Array.isArray(plan.rooms) && plan.rooms.length) {
		var minRX = Infinity, minRY = Infinity, maxRX = -Infinity, maxRY = -Infinity;
		plan.rooms.forEach(function(r) {
			if (r.x < minRX) minRX = r.x;
			if (r.y < minRY) minRY = r.y;
			if (r.x + r.w > maxRX) maxRX = r.x + r.w;
			if (r.y + r.h > maxRY) maxRY = r.y + r.h;
		});
		bx0 = minRX - 12; by0 = minRY - 12; bx1 = maxRX + 12; by1 = maxRY + 12;
	}
	if (iso)
		g.setAttribute('data-iso', '1');

	function pointsOf(list) {
		return list.map(function(p) { return (Math.round(p.x * 10) / 10) + ',' + (Math.round(p.y * 10) / 10); }).join(' ');
	}
	if (iso) {
		/* Floating slab thickness drawn underneath the isometric plane. The two
		 * visible side faces must follow the CURRENT projection: pick the plan
		 * edges whose projected midpoints sit lowest on screen (the two edges
		 * incident to the lowest projected corner), instead of hard-coded
		 * by1/bx1 which end up on the back after a half-circle rotation. */
		var mxc = (bx0 + bx1) / 2, myc = (by0 + by1) / 2;
		var cand = [
			{ key: 'bottom', x0: bx0, y0: by1, x1: bx1, y1: by1, v: m.b * mxc + m.d * by1 },
			{ key: 'top', x0: bx0, y0: by0, x1: bx1, y1: by0, v: m.b * mxc + m.d * by0 },
			{ key: 'right', x0: bx1, y0: by0, x1: bx1, y1: by1, v: m.b * bx1 + m.d * myc },
			{ key: 'left', x0: bx0, y0: by0, x1: bx0, y1: by1, v: m.b * bx0 + m.d * myc }
		].sort(function(a, b) { return b.v - a.v; }).slice(0, 2);
		/* Keep the canonical bottom-then-right order at the default azimuth so
		 * the classic shading (side/side2) is preserved. */
		var canon = { bottom: 0, right: 1, top: 2, left: 3 };
		cand.sort(function(a, b) { return canon[a.key] - canon[b.key]; });
		var plate = svgNode('g', { 'class': 'zmesh-fp-iso-base' }, cand.map(function(e, i) {
			return svgNode('polygon', {
				'class': i === 0 ? 'zmesh-fp-iso-base-side' : 'zmesh-fp-iso-base-side2',
				'data-base-edge': e.key,
				'points': [
					projectPoint(m, e.x0, e.y0, -14), projectPoint(m, e.x1, e.y1, -14),
					projectPoint(m, e.x1, e.y1, 0), projectPoint(m, e.x0, e.y0, 0)
				].map(function(p) { return (Math.round(p.x * 10) / 10) + ',' + (Math.round(p.y * 10) / 10); }).join(' ')
			});
		}));
		g.appendChild(plate);
	}

	var plane = iso ? svgNode('g', { 'class': 'zmesh-fp-iso-plane', 'transform': isoMatrixStr(m) }) : null;
	if (plane)
		g.appendChild(plane);
	var host = plane || g;

	var patId = 'zmeshFloorGrainPat' + (++FLOOR_GRAIN_SEQ);
	var defs = svgNode('defs', {});
	defs.appendChild(svgNode('pattern', { 'id': patId, 'width': 140, 'height': 26, 'patternUnits': 'userSpaceOnUse' }, [
		svgNode('line', { 'class': 'zmesh-fp-grain-line', 'x1': 0, 'y1': 25.5, 'x2': 140, 'y2': 25.5, 'stroke-width': 1 })
	]));
	host.appendChild(defs);

	var nodes = (plan.kind === 'custom') ? buildCustomArtwork(plan) : buildTemplateArtwork(plan.template || plan);
	var labelLayer = null;
	nodes.forEach(function(n) {
		var cls = (n && n.getAttribute && n.getAttribute('class')) || '';
		if (cls.indexOf('zmesh-fp-label-group') >= 0) {
			if (!labelLayer)
				labelLayer = svgNode('g', { 'class': 'zmesh-fp-label-layer', 'pointer-events': 'none' });
			labelLayer.appendChild(n);
			return;
		}
		host.appendChild(n);
		if (iso && (cls.indexOf('zmesh-fp-board') >= 0 || (cls.indexOf('zmesh-fp-floor') >= 0 && cls.indexOf('zmesh-fp-room') < 0))) {
			if (typeof n.setAttribute === 'function') {
				n.setAttribute('x', String(bx0));
				n.setAttribute('y', String(by0));
				n.setAttribute('width', String(bx1 - bx0));
				n.setAttribute('height', String(by1 - by0));
			}
		}
		if (plan.kind !== 'custom' && cls.indexOf('zmesh-fp-roomfill') >= 0 && cls.indexOf('zmesh-fp-overlay-room') < 0) {
			host.appendChild(svgNode('rect', {
				'class': 'zmesh-fp-room-grain',
				'x': n.getAttribute('x'), 'y': n.getAttribute('y'),
				'width': n.getAttribute('width'), 'height': n.getAttribute('height'),
				'rx': n.getAttribute('rx'), 'fill': 'url(#' + patId + ')', 'pointer-events': 'none'
			}));
		}
	});
	if (iso) {
		g.appendChild(buildIsoWalls(plan, m));
		if (labelLayer) {
			Array.prototype.forEach.call(labelLayer.childNodes || labelLayer.children || [], function(lg) {
				var ax = Number(lg.getAttribute('data-anchor-x')), ay = Number(lg.getAttribute('data-anchor-y'));
				var sp = projectPoint(m, ax, ay, 0);
				lg.setAttribute('data-anchor-x', String(Math.round(sp.x * 10) / 10));
				lg.setAttribute('data-anchor-y', String(Math.round(sp.y * 10) / 10));
			});
			g.appendChild(labelLayer);
		}
	} else if (labelLayer) {
		g.appendChild(labelLayer);
	}
	return g;
}

function buildRoomOverlayGroup(plan, opts) {
	var g = svgNode('g', { 'class': 'zmesh-fp-rooms' });
	if (!plan || !Array.isArray(plan.rooms))
		return g;
	var holder = g;
	if (opts && opts.iso) {
		holder = svgNode('g', { 'transform': isoMatrixStr(isoMatrix(plan)) });
		g.appendChild(holder);
	}
	plan.rooms.forEach(function(rm) {
		holder.appendChild(svgNode('rect', {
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

/* Convert a mouse event to floor-plan (SVG user) coordinates via the screen
 * CTM inverse. Falls back to a manual affine inverse so plain matrix objects
 * work too (offline tests, older browsers). */
function svgPlanPoint(svg, evt) {
	if (!svg || !evt)
		return null;
	var x = Number(evt.clientX), y = Number(evt.clientY);
	if (!isFinite(x) || !isFinite(y))
		return null;
	var ctm = (typeof svg.getScreenCTM === 'function') ? svg.getScreenCTM() : null;
	if (!ctm || !isFinite(Number(ctm.a)) || !isFinite(Number(ctm.d)))
		return { x: x, y: y };
	var det = Number(ctm.a) * Number(ctm.d) - Number(ctm.b) * Number(ctm.c);
	if (!det || !isFinite(det))
		return { x: x, y: y };
	var dx = x - Number(ctm.e);
	var dy = y - Number(ctm.f);
	return {
		x: (Number(ctm.d) * dx - Number(ctm.c) * dy) / det,
		y: (-Number(ctm.b) * dx + Number(ctm.a) * dy) / det
	};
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
	var stage = (opts && opts.stage) ||
		(typeof svg.closest === 'function' && svg.closest('.zmesh-fp-editor-stage')) ||
		svg.parentElement || svg;
	var isIso = !!(opts && opts.iso) || svg.getAttribute('data-iso') === '1';
	var active = null;
	var rafId = 0;

	function liveSvg() {
		return (stage.querySelector && (stage.querySelector('.zmesh-fp-editor-merge-main svg') || stage.querySelector('svg'))) || svg;
	}
	function screenScale() {
		var el = liveSvg();
		var vb = String(el.getAttribute('viewBox') || '0 0 1000 680').trim().split(/\s+/);
		var vw = Number(vb[2]) > 0 ? Number(vb[2]) : 1000;
		var rect = el.getBoundingClientRect();
		return rect.width > 0 ? (rect.width / vw) : 1;
	}
	function planDelta(sx, sy) {
		var hitEl = (active.hit && active.hit.isConnected !== false) ? active.hit : null;
		var ctm = hitEl && typeof hitEl.getScreenCTM === 'function' ? hitEl.getScreenCTM() : null;
		if (ctm && typeof ctm.a === 'number' && typeof ctm.d === 'number') {
			var cdet = ctm.a * ctm.d - ctm.b * ctm.c;
			if (cdet && isFinite(cdet))
				return { dx: (ctm.d * sx - ctm.c * sy) / cdet, dy: (-ctm.b * sx + ctm.a * sy) / cdet };
		}
		var sc = active.scale || 1;
		var m = active.isoM;
		var vx = sx / sc, vy = sy / sc;
		var det = m.a * m.d - m.b * m.c;
		if (!det || !isFinite(det))
			return { dx: vx, dy: vy };
		return { dx: (m.d * vx - m.c * vy) / det, dy: (-m.b * vx + m.a * vy) / det };
	}
	function flushMove() {
		rafId = 0;
		if (!active || !active.pending)
			return;
		var p = active.pending;
		active.pending = null;
		var dx, dy;
		if (isIso) {
			var pd = planDelta(p.clientX - active.clientX, p.clientY - active.clientY);
			dx = pd.dx;
			dy = pd.dy;
		} else {
			dx = (p.clientX - active.clientX) / active.scale;
			dy = (p.clientY - active.clientY) / active.scale;
		}
		if (!active.moved && Math.abs(dx) < 3 && Math.abs(dy) < 3)
			return;
		active.moved = true;
		opts.onMove(active.rid, dx, dy);
	}
	function onMove(ev) {
		if (!active || (active.pointerId != null && ev.pointerId !== active.pointerId))
			return;
		if (stage.isConnected === false) {
			onCancel(null);
			return;
		}
		active.pending = { clientX: ev.clientX, clientY: ev.clientY };
		if (!rafId)
			rafId = window.requestAnimationFrame(flushMove);
		if (ev.cancelable)
			ev.preventDefault();
	}
	function detachDragListeners() {
		if (typeof window.removeEventListener === 'function') {
			window.removeEventListener('pointermove', onMove);
			window.removeEventListener('pointerup', onUp);
			window.removeEventListener('pointercancel', onCancel);
			window.removeEventListener('blur', onBlur);
		}
		stage.removeEventListener('lostpointercapture', onLostCapture);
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
		detachDragListeners();
		if (cur.pointerId != null) {
			try { stage.releasePointerCapture(cur.pointerId); } catch (e) {}
		}
		if (typeof opts.onEnd === 'function')
			opts.onEnd(cur.rid, cur.moved);
	}
	/* Abnormal interruption (pointercancel, unexpected lostpointercapture or
	 * window blur): drop pending rAF movement and restore the pre-drag draft
	 * coordinates before onEnd closes the drag session.  Normal pointerup has
	 * already set active = null and detached listeners, so a trailing
	 * lostpointercapture fired after releasePointerCapture is a no-op. */
	function onCancel(ev) {
		if (!active || (ev && ev.pointerId != null && ev.pointerId !== active.pointerId))
			return;
		var cur = active;
		if (rafId) {
			window.cancelAnimationFrame(rafId);
			rafId = 0;
		}
		cur.pending = null;
		active = null;
		stage.classList.remove('is-room-dragging');
		detachDragListeners();
		if (cur.pointerId != null) {
			try { stage.releasePointerCapture(cur.pointerId); } catch (e) {}
		}
		if (cur.moved && typeof opts.onMove === 'function')
			opts.onMove(cur.rid, 0, 0);
		if (typeof opts.onEnd === 'function')
			opts.onEnd(cur.rid, false);
	}
	function onLostCapture(ev) {
		if (active && active.pointerId != null && ev && ev.pointerId != null && ev.pointerId !== active.pointerId)
			return;
		onCancel(ev);
	}
	function onBlur() {
		onCancel(null);
	}
	Array.prototype.forEach.call(hits, function(hit) {
		hit.addEventListener('pointerdown', function(ev) {
			if (active || (ev.button !== undefined && ev.button !== 0))
				return;
			var rid = hit.getAttribute('data-editor-room-id');
			if (!rid)
				return;
			var sc = screenScale();
			var vb = String((liveSvg().getAttribute('viewBox') || '0 0 1000 680')).trim().split(/\s+/);
			if (typeof opts.onStart === 'function')
				opts.onStart(rid);
			active = {
				rid: rid,
				hit: hit,
				isoM: isIso ? isoMatrix({ width: Number(vb[2]) || 1000, height: Number(vb[3]) || 680 }) : null,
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
			if (typeof window.addEventListener === 'function') {
				window.addEventListener('pointermove', onMove, { passive: false });
				window.addEventListener('pointerup', onUp);
				window.addEventListener('pointercancel', onCancel);
				window.addEventListener('blur', onBlur);
			}
			stage.addEventListener('lostpointercapture', onLostCapture);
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
	if (opts.iso === true)
		return buildEditorIsoPreviewSvg(pxList, base, svg, opts);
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

/* Isometric editor preview: all geometry is generated programmatically from
 * the draft room rectangles. Room fills and hit targets live in the
 * isometric plane (matrix transform), while labels are placed in screen
 * coordinates so their text stays upright and readable. */
function buildEditorIsoPreviewSvg(pxList, base, baseSvg, opts) {
	var W = Number(base.width) || 1000, H = Number(base.height) || 680;
	var planObj = {
		width: W,
		height: H,
		rooms: pxList,
		outer: base.outer || null,
		levels: [],
		loose: true,
		area: 0
	};
	var m = isoMatrix(planObj);
	var svg = svgNode('svg', {
		'class': baseSvg.getAttribute('class') || 'zmesh-fp-preview-svg',
		'viewBox': '0 0 ' + W + ' ' + H,
		'preserveAspectRatio': baseSvg.getAttribute('preserveAspectRatio') || 'xMidYMid meet',
		'aria-hidden': 'true',
		'data-iso': '1'
	});
	var matrixStr = isoMatrixStr(m);
	function ptStr(p) {
		return (Math.round(p.x * 10) / 10) + ',' + (Math.round(p.y * 10) / 10);
	}

	if (pxList.length) {
		var minX = Infinity, minY = Infinity, maxX = -Infinity, maxY = -Infinity;
		pxList.forEach(function(r) {
			minX = Math.min(minX, r.x); minY = Math.min(minY, r.y);
			maxX = Math.max(maxX, r.x + r.w); maxY = Math.max(maxY, r.y + r.h);
		});
		svg.appendChild(svgNode('g', { 'class': 'zmesh-fp-iso-base' }, [
			svgNode('polygon', { 'class': 'zmesh-fp-iso-base-side', 'points': [
				projectPoint(m, minX - 6, maxY + 6, -12), projectPoint(m, maxX + 6, maxY + 6, -12),
				projectPoint(m, maxX + 6, maxY + 6, 0), projectPoint(m, minX - 6, maxY + 6, 0) ].map(ptStr).join(' ') }),
			svgNode('polygon', { 'class': 'zmesh-fp-iso-base-side2', 'points': [
				projectPoint(m, maxX + 6, minY - 6, -12), projectPoint(m, maxX + 6, maxY + 6, -12),
				projectPoint(m, maxX + 6, maxY + 6, 0), projectPoint(m, maxX + 6, minY - 6, 0) ].map(ptStr).join(' ') })
		]));
	}

	var plane = svgNode('g', { 'class': 'zmesh-fp-iso-plane zmesh-fp-editor-plane', 'transform': matrixStr });
	pxList.forEach(function(rm) {
		plane.appendChild(svgNode('rect', {
			'class': 'zmesh-fp-floor', x: rm.x, y: rm.y, width: rm.w, height: rm.h, rx: 8
		}));
	});
	var tones = assignRoomTones(pxList);
	pxList.forEach(function(rm, i) {
		var inset = Math.min(FLOOR_CORRIDOR_INSET, Math.min(rm.w, rm.h) * 0.12);
		plane.appendChild(svgNode('rect', {
			'class': 'zmesh-fp-roomfill' + roomKindClass(rm) + ' zmesh-fp-tone' + tones[i],
			'data-room-id': rm.id,
			'data-kind': rm.kind || 'room',
			'data-zone': roomZoneOf(rm),
			x: round1(rm.x + inset), y: round1(rm.y + inset),
			width: round1(Math.max(8, rm.w - inset * 2)),
			height: round1(Math.max(8, rm.h - inset * 2)),
			rx: 10
		}));
	});
	svg.appendChild(plane);
	svg.appendChild(buildIsoWalls(planObj, m));

	var labelLayer = svgNode('g', { 'class': 'zmesh-fp-label-layer', 'pointer-events': 'none' });
	pxList.forEach(function(rm) {
		var cxPlan = rm.x + rm.w / 2, cyPlan = rm.y + rm.h / 2;
		var sp = projectPoint(m, cxPlan, cyPlan, 0);
		var cx = round1(sp.x), cy = round1(sp.y);
		var fontSize = 13;
		var maxW = Math.max(48, Math.abs(m.a * rm.w) - 8);
		var name = roomDisplayName(rm) || _('Room');
		var nameTxt = fitLabelText(name, maxW, fontSize);
		var chipW = round1(Math.min(maxW + 12, textWidthApprox(nameTxt, fontSize) + 20));
		var chipH = 24;
		var group = svgNode('g', {
			'class': 'zmesh-fp-label-group',
			'data-room-id': rm.id,
			'data-anchor-x': cx,
			'data-anchor-y': cy
		}, [
			svgNode('rect', {
				'class': 'zmesh-fp-label-chip',
				'data-room-id': rm.id,
				x: round1(cx - chipW / 2), y: round1(cy - chipH / 2),
				width: chipW, height: chipH, rx: 8, 'pointer-events': 'none'
			}),
			svgNode('text', {
				'class': 'zmesh-fp-label',
				'data-room-id': rm.id,
				x: cx, y: round1(cy + fontSize * 0.35),
				'text-anchor': 'middle', 'font-size': fontSize
			}, [ nameTxt ])
		]);
		labelLayer.appendChild(group);
	});
	svg.appendChild(labelLayer);

	if (opts.interactive !== false && pxList.length) {
		var hitLayer = svgNode('g', { 'class': 'zmesh-fp-editor-hits', 'transform': matrixStr });
		pxList.forEach(function(rm) {
			hitLayer.appendChild(svgNode('rect', {
				'class': 'zmesh-fp-editor-hit',
				'x': round1(rm.x), 'y': round1(rm.y),
				'width': round1(rm.w), 'height': round1(rm.h),
				'rx': 5,
				'data-editor-room-id': rm.id,
				'data-room-id': rm.id
			}));
		});
		svg.appendChild(hitLayer);
	}
	return svg;
}

/* ---- Export / import of locally saved floor plan configuration -------- */
/* ---- Multi-floor model: floor name, ceiling height and slab material ----
 * Each floor binds a floor-plan template so room edits and device positions
 * stay separate per floor via the existing per-plan storage maps. */
var FLOORS_KEY = 'zmesh.fp.floors.v1';
var FLOOR_MAX_COUNT = 16;
var SLAB_ATTENUATION_DB = { concrete: 18, wood: 7, open: 1.5 };
var WALL_ATTENUATION_DB = { glass: 2.5, wood: 3, brick: 7, lowe: 10, concrete: 12 };

/* Floor merge display preference: which floors to view together. */
var FLOOR_MERGE_KEY = 'zmesh.fp.floor.merge.v1';
function getFloorMerge() {
	var all = listFloors();
	var defIdx = all.items.map(function(_, i) { return i; });
	try {
		var raw = window.localStorage.getItem(FLOOR_MERGE_KEY);
		if (raw) {
			var o = JSON.parse(raw);
			var arr = Array.isArray(o && o.floors) ? o.floors : defIdx;
			var clean = arr.filter(function(v, pos, arr2) {
				return Number.isInteger(v) && v >= 0 && v < all.items.length && arr2.indexOf(v) === pos;
			});
			return { enabled: !!(o && o.enabled), floors: clean.length ? clean.sort(function(a, b) { return a - b; }) : [all.active] };
		}
	} catch (e) {}
	return { enabled: false, floors: defIdx };
}

function setFloorMerge(enabled, floors) {
	pushPlanUndo();
	var all = listFloors();
	var clean = (Array.isArray(floors) ? floors : all.items.map(function(_, i) { return i; })).filter(function(v, pos, a) {
		return Number.isInteger(v) && v >= 0 && v < all.items.length && a.indexOf(v) === pos;
	});
	if (!clean.length)
		clean = [all.active];
	clean.sort(function(a, b) { return a - b; });
	var out = { enabled: !!enabled, floors: clean };
	try {
		window.localStorage.setItem(FLOOR_MERGE_KEY, JSON.stringify(out));
		return true;
	} catch (e) {
		return false;
	}
}

function slabAttenuationDb(slab) {
	return Object.prototype.hasOwnProperty.call(SLAB_ATTENUATION_DB, slab) ? SLAB_ATTENUATION_DB[slab] : SLAB_ATTENUATION_DB.concrete;
}

function listSlabOptions() {
	return [
		{ key: 'concrete', attenDb: SLAB_ATTENUATION_DB.concrete },
		{ key: 'wood', attenDb: SLAB_ATTENUATION_DB.wood },
		{ key: 'open', attenDb: SLAB_ATTENUATION_DB.open }
	];
}

function listWallMaterials() {
	return [
		{ key: 'glass', attenDb: WALL_ATTENUATION_DB.glass },
		{ key: 'wood', attenDb: WALL_ATTENUATION_DB.wood },
		{ key: 'brick', attenDb: WALL_ATTENUATION_DB.brick },
		{ key: 'lowe', attenDb: WALL_ATTENUATION_DB.lowe },
		{ key: 'concrete', attenDb: WALL_ATTENUATION_DB.concrete }
	];
}

function sanitizeFloorName(name, fallback) {
	var s = String(name == null ? '' : name)
		.replace(/[\u0000-\u001f\u007f\u200b-\u200f\u202a-\u202e\u2066-\u2069\ufeff]/g, '')
		.trim().slice(0, 16);
	return s || fallback;
}

function validPlanIdOrDefault(pid, hasCustom) {
	if (pid === 'custom' && (hasCustom !== undefined ? hasCustom : getCustomPlan()))
		return 'custom';
	return findTemplate(pid) ? pid : DEFAULT_TEMPLATE_ID;
}

function sanitizeFloors(raw, hasCustom, fallbackPlanId) {
	var items = [];
	var arr = raw && Array.isArray(raw.items) ? raw.items : [];
	for (var i = 0; i < arr.length && items.length < FLOOR_MAX_COUNT; i++) {
		var it = arr[i];
		if (!it || typeof it !== 'object' || Array.isArray(it))
			continue;
		var n = items.length;
		var hm = Number(it.heightM);
		items.push({
			id: 'flr-' + (n + 1) + '-' + (Number(it.idNum) || (n + 1)),
			name: sanitizeFloorName(it.name, (n + 1) + 'F'),
			planId: validPlanIdOrDefault(it.planId, hasCustom),
			heightM: isFinite(hm) ? Math.round(Math.min(6, Math.max(2.2, hm)) * 10) / 10 : 3,
			slab: Object.prototype.hasOwnProperty.call(SLAB_ATTENUATION_DB, it.slab) ? it.slab : 'concrete'
		});
	}
	if (!items.length) {
		items.push({ id: 'flr-1-1', name: '1F', planId: fallbackPlanId || getPlanId(), heightM: 3, slab: 'concrete' });
	}
	var active = Number(raw && raw.active);
	if (!isFinite(active) || active < 0 || active >= items.length)
		active = 0;
	return { active: Math.floor(active), items: items };
}

function loadFloorsRaw() {
	var raw = storeGet(FLOORS_KEY);
	if (!raw)
		return null;
	try {
		return JSON.parse(raw);
	} catch (e) {
		return null;
	}
}

function listFloors() {
	return sanitizeFloors(loadFloorsRaw());
}

function saveFloors(obj) {
	storeSet(FLOORS_KEY, JSON.stringify(obj));
	return obj;
}

function applyFloorPlan(item) {
	if (item)
		storeSet(PLAN_KEY, item.planId);
}

function getActiveFloorIndex() {
	var f = listFloors();
	return f.active;
}

function getActiveFloor() {
	var f = listFloors();
	return f.items[f.active];
}

function setActiveFloor(i) {
	pushPlanUndo();
	var f = listFloors();
	i = Math.floor(Number(i));
	if (!isFinite(i) || i < 0 || i >= f.items.length)
		return f;
	f.active = i;
	saveFloors(f);
	applyFloorPlan(f.items[i]);
	return f;
}

function addFloor(opts) {
	pushPlanUndo();
	var f = listFloors();
	if (f.items.length >= FLOOR_MAX_COUNT)
		return f;
	opts = opts || {};
	var prev = f.items[f.active];
	var n = f.items.length;
	var templateIds = listTemplates().map(function(t) { return t.id; });
	var chosenPlan = opts.planId ? validPlanIdOrDefault(opts.planId) : null;
	if (!chosenPlan) {
		/* Prefer an unused template so the new floor gets its own layout map. */
		chosenPlan = templateIds.filter(function(tid) {
			return !f.items.some(function(it) { return it.planId === tid; });
		})[0] || prev.planId;
	}
	var item = {
		id: 'flr-' + (n + 1) + '-' + ((Number(opts.idNum) || Date.now()) % 1000000000),
		name: sanitizeFloorName(opts.name, (n + 1) + 'F'),
		planId: chosenPlan,
		heightM: prev.heightM,
		slab: opts.slab || prev.slab
	};
	/* Optionally inherit the previous floor's layout snapshot under the new planId. */
	if (opts.copyFromActive !== false && item.planId !== prev.planId) {
		var posAll = loadAllPositions();
		var editAll = loadEdits();
		if (posAll[prev.planId]) posAll[item.planId] = JSON.parse(JSON.stringify(posAll[prev.planId]));
		if (editAll[prev.planId]) editAll[item.planId] = JSON.parse(JSON.stringify(editAll[prev.planId]));
		storeSet(POS_KEY, JSON.stringify(posAll));
		storeSet(EDIT_KEY, JSON.stringify(editAll));
	}
	f.items.push(item);
	f.active = f.items.length - 1;
	item.planId = chosenPlan;
	f = sanitizeFloors(f);
	saveFloors(f);
	applyFloorPlan(f.items[f.active]);
	return f;
}

function replaceFloors(items, activeIdx) {
	pushPlanUndo();
	var clean = sanitizeFloors({ items: items, active: activeIdx });
	saveFloors(clean);
	applyFloorPlan(clean.items[clean.active]);
	return clean;
}

function adjustFloorCount(count) {
	pushPlanUndo();
	var f = listFloors();
	var target = Math.floor(Number(count));
	if (!isFinite(target))
		return f;
	target = Math.max(1, Math.min(FLOOR_MAX_COUNT, target));
	var templateIds = listTemplates().map(function(t) { return t.id; });
	var used = f.items.map(function(it) { return it.planId; });
	while (f.items.length < target) {
		var last = f.items[f.items.length - 1];
		var n = f.items.length;
		var freeTpl = templateIds.filter(function(tid) { return used.indexOf(tid) < 0; })[0] || last.planId;
		f.items.push({
			id: 'flr-' + (n + 1) + '-' + ((Date.now() + n) % 1000000000),
			name: (n + 1) + 'F',
			planId: freeTpl,
			heightM: last.heightM,
			slab: last.slab
		});
		used.push(f.items[f.items.length - 1].planId);
	}
	if (f.items.length > target)
		f.items = f.items.slice(0, target);
	if (f.active >= f.items.length)
		f.active = f.items.length - 1;
	f = sanitizeFloors(f);
	saveFloors(f);
	applyFloorPlan(f.items[f.active]);
	return f;
}

function updateFloor(i, patch) {
	pushPlanUndo();
	var f = listFloors();
	i = Math.floor(Number(i));
	if (!isFinite(i) || i < 0 || i >= f.items.length)
		return f;
	patch = patch || {};
	var it = f.items[i];
	if (patch.name !== undefined)
		it.name = sanitizeFloorName(patch.name, it.name);
	if (patch.heightM !== undefined) {
		var hm = Number(patch.heightM);
		if (isFinite(hm))
			it.heightM = Math.round(Math.min(6, Math.max(2.2, hm)) * 10) / 10;
	}
	if (patch.slab && Object.prototype.hasOwnProperty.call(SLAB_ATTENUATION_DB, patch.slab))
		it.slab = patch.slab;
	if (patch.planId)
		it.planId = validPlanIdOrDefault(patch.planId);
	f = sanitizeFloors(f);
	saveFloors(f);
	if (i === f.active)
		applyFloorPlan(f.items[i]);
	return f;
}

function removeFloor(i) {
	pushPlanUndo();
	var f = listFloors();
	i = Math.floor(Number(i));
	if (f.items.length <= 1 || !isFinite(i) || i < 0 || i >= f.items.length)
		return f;
	f.items.splice(i, 1);
	if (f.active >= f.items.length)
		f.active = f.items.length - 1;
	else if (i < f.active)
		f.active -= 1;
	f = sanitizeFloors(f);
	saveFloors(f);
	applyFloorPlan(f.items[f.active]);
	return f;
}

/* Keep this browser preference out of router storage, even on import. */
var COVERAGE_KEY = 'zmesh.fp.coverage.v1';
var EXPORT_FORMAT = 'zmesh-floorplan';
var EXPORT_VERSION = 1;

function coverageEnabled() {
	try {
		return window.localStorage.getItem(COVERAGE_KEY) === '1';
	} catch (e) {
		return false;
	}
}
function setCoverageEnabled(on) {
	try {
		if (on)
			window.localStorage.setItem(COVERAGE_KEY, '1');
		else
			window.localStorage.removeItem(COVERAGE_KEY);
		return true;
	} catch (e) {
		return false;
	}
}

/* ---- Session-level undo / redo (never persisted) ---------------------- */
/* Snapshot-based undo for explicit user changes only: every public mutation
 * entry point pushes the pre-change exportState() JSON onto a bounded stack.
 * Restore reuses importState() including its full rollback path; the
 * UNDO_RESTORING guard keeps the restore itself from pushing new snapshots
 * and from fighting the persist retry queue (flushPersist is reused as-is). */
var UNDO_LIMIT = 25;
var UNDO_STACK = [];
var REDO_STACK = [];
var UNDO_RESTORING = false;
var UNDO_SUPPRESS = 0;

function planSnapshotJson() {
	return JSON.stringify(exportState());
}

function pushPlanUndo() {
	if (UNDO_RESTORING || UNDO_SUPPRESS > 0)
		return;
	var snap = planSnapshotJson();
	if (UNDO_STACK.length && UNDO_STACK[UNDO_STACK.length - 1] === snap)
		return;
	UNDO_STACK.push(snap);
	if (UNDO_STACK.length > UNDO_LIMIT)
		UNDO_STACK.shift();
	REDO_STACK.length = 0;
}

function planCanUndo() {
	return UNDO_STACK.length > 0;
}

function planCanRedo() {
	return REDO_STACK.length > 0;
}

function applyUndoSnapshot(snap) {
	UNDO_RESTORING = true;
	try {
		importState(snap);
	} catch (e) {
		return false;
	} finally {
		UNDO_RESTORING = false;
	}
	flushPersist();
	return true;
}

function planUndo() {
	if (!UNDO_STACK.length || UNDO_RESTORING)
		return false;
	var snap = UNDO_STACK[UNDO_STACK.length - 1];
	var cur = planSnapshotJson();
	if (!applyUndoSnapshot(snap))
		return false;
	UNDO_STACK.pop();
	REDO_STACK.push(cur);
	if (REDO_STACK.length > UNDO_LIMIT)
		REDO_STACK.shift();
	return true;
}

function planRedo() {
	if (!REDO_STACK.length || UNDO_RESTORING)
		return false;
	var snap = REDO_STACK[REDO_STACK.length - 1];
	var cur = planSnapshotJson();
	if (!applyUndoSnapshot(snap))
		return false;
	REDO_STACK.pop();
	UNDO_STACK.push(cur);
	if (UNDO_STACK.length > UNDO_LIMIT)
		UNDO_STACK.shift();
	return true;
}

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
		coverage: coverageEnabled(),
		floors: listFloors(),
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
		if (isUnsafeKey(pid) || !/^[A-Za-z0-9_-]{1,64}$/.test(pid))
			return;
		var entry = obj[pid];
		if (!entry || !Array.isArray(entry.rooms) || entry.rooms.length > 60)
			return;
		var rooms = entry.rooms.map(function(r, idx) { return normalizeRoom(r, idx); });
		/* Plan-level scale calibration is whitelisted here so exports keep it. */
		var calibPpm = (entry.calib) ? Number(entry.calib.ppm) : NaN;
		if (rooms.length)
			out[pid] = (isFinite(calibPpm) && calibPpm > 0) ?
				{ rooms: rooms, calib: { ppm: calibPpm } } : { rooms: rooms };
		else if (isFinite(calibPpm) && calibPpm > 0)
			out[pid] = { rooms: [], calib: { ppm: calibPpm } };
	});
	return out;
}

function sanitizeExportedPositions(obj) {
	var out = {};
	if (!obj || typeof obj !== 'object' || Array.isArray(obj))
		return out;
	Object.keys(obj).slice(0, 40).forEach(function(pid) {
		if (isUnsafeKey(pid) || !/^[A-Za-z0-9_-]{1,64}$/.test(pid))
			return;
		var clean = sanitizePositionMap(obj[pid]);
		if (Object.keys(clean).length)
			out[pid] = clean;
	});
	return out;
}

function importState(obj) {
	if (typeof obj === 'string') {
		try {
			obj = JSON.parse(obj);
		} catch (e) {
			throw new Error(_('Unsupported floor plan configuration file.'));
		}
	}
	if (!obj || typeof obj !== 'object' || Array.isArray(obj) || obj.format !== EXPORT_FORMAT || +obj.version !== EXPORT_VERSION)
		throw new Error(_('Unsupported floor plan configuration file.'));
	var unsafeKeys = [ '__proto__', 'constructor', 'prototype' ];
	function hasOwnUnsafe(o) {
		if (!o || typeof o !== 'object')
			return false;
		for (var i = 0; i < unsafeKeys.length; i++) {
			if (Object.prototype.hasOwnProperty.call(o, unsafeKeys[i]))
				return true;
		}
		return false;
	}
	if (hasOwnUnsafe(obj) || hasOwnUnsafe(obj.positions) || hasOwnUnsafe(obj.edits) ||
	    hasOwnUnsafe(obj.custom) || hasOwnUnsafe(obj.floors))
		throw new Error(_('Unsupported floor plan configuration file.'));
	var custom = null;
	if (obj.custom != null) {
		if (typeof obj.custom !== 'object' || Array.isArray(obj.custom))
			throw new Error(_('Invalid custom floor plan image in the configuration file.'));
		var du = sanitizeDataUrl(obj.custom.dataUrl);
		if (!du || du.length > MAX_CUSTOM_DATA_LEN)
			throw new Error(_('Invalid custom floor plan image in the configuration file.'));
		var hdrDim = parseImageDimensions(du);
		if (hdrDim && !isImageSizeWithinLimits(hdrDim.width, hdrDim.height))
			throw new Error(IMAGE_PIXEL_LIMIT_MSG);
		var asp = Number(obj.custom.aspect);
		custom = {
			dataUrl: du,
			name: String(obj.custom.name || '')
				.replace(/[\u0000-\u001f\u007f\u200b-\u200f\u202a-\u202e\u2066-\u2069\ufeff]/g, '')
				.trim()
				.slice(0, 80),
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
	/* Compute every derived value (including floors -> active plan and layout
	 * mode) BEFORE touching storage so stored MODE_KEY, getLayoutMode() and
	 * the returned layoutMode always agree. */
	var floorsPayload = null;
	if (obj.floors != null) {
		var cleanFloors = sanitizeFloors(obj.floors, !!custom, planId);
		floorsPayload = JSON.stringify(cleanFloors);
		if (cleanFloors.items.length)
			planId = cleanFloors.items[cleanFloors.active].planId;
	}
	/* Keep imported keys within the router-side topology_ui.json ceilings
	 * (650000 chars for zmesh.fp.custom.v1, 60000 per metadata key, 700000
	 * total with 10 KB margin for JSON framing/other keys). */
	var customPayload = custom ? JSON.stringify(custom) : '';
	var posPayload = JSON.stringify(positions);
	var editPayload = JSON.stringify(edits);
	var totalBytes = customPayload.length + posPayload.length + editPayload.length +
		(floorsPayload !== null ? floorsPayload.length : 0) + planId.length + layoutMode.length;
	if (customPayload.length > 650000 ||
	    posPayload.length > 60000 ||
	    editPayload.length > 60000 ||
	    (floorsPayload !== null && floorsPayload.length > 60000) ||
	    totalBytes > 690000)
		throw new Error(_('Could not save the floor plan: browser storage is full. Try a smaller image.'));

	/* Batch import is an explicit user change: snapshot for undo before any
	 * storage mutation (skipped while an undo restore is in progress). */
	pushPlanUndo();

	/* Snapshot every key this function can write (including FLOORS_KEY) plus
	 * the pending persistence queues, so any mid-apply failure restores the
	 * exact pre-call in-memory and pending state. */
	var tracked = [ CUSTOM_KEY, POS_KEY, EDIT_KEY, PLAN_KEY, MODE_KEY, FLOORS_KEY ];
	var prev = tracked.map(function(k) {
		var hadKey = Object.prototype.hasOwnProperty.call(MEM_STORE, k);
		return { key: k, hadKey: hadKey, value: hadKey ? MEM_STORE[k] : null };
	});
	var prevPendingSet = Object.assign({}, PENDING_SET);
	var prevPendingDel = Object.assign({}, PENDING_DEL);
	var rollback = function() {
		prev.forEach(function(p) {
			if (p.hadKey)
				MEM_STORE[p.key] = p.value;
			else
				delete MEM_STORE[p.key];
		});
		Object.keys(PENDING_SET).forEach(function(k) { delete PENDING_SET[k]; });
		Object.keys(prevPendingSet).forEach(function(k) { PENDING_SET[k] = prevPendingSet[k]; });
		Object.keys(PENDING_DEL).forEach(function(k) { delete PENDING_DEL[k]; });
		Object.keys(prevPendingDel).forEach(function(k) { PENDING_DEL[k] = prevPendingDel[k]; });
		if (PERSIST_FN && (Object.keys(PENDING_SET).length || Object.keys(PENDING_DEL).length))
			scheduleFlush();
	};

	try {
		if (custom) {
			if (storeSet(CUSTOM_KEY, customPayload) !== true)
				throw new Error('storeSet failed');
		} else {
			storeRemove(CUSTOM_KEY);
		}
		if (floorsPayload !== null) {
			if (storeSet(FLOORS_KEY, floorsPayload) !== true)
				throw new Error('storeSet failed');
		} else {
			storeRemove(FLOORS_KEY);
		}
		if (storeSet(POS_KEY, posPayload) !== true ||
			storeSet(EDIT_KEY, editPayload) !== true ||
			storeSet(PLAN_KEY, planId) !== true ||
			storeSet(MODE_KEY, layoutMode) !== true)
			throw new Error('storeSet failed');
	} catch (e) {
		rollback();
		throw new Error(_('Could not save the imported floor plan: browser storage is full.'));
	}
	return {
		planId: planId,
		layoutMode: layoutMode,
		coverage: coverage,
		hasCustom: !!custom,
		rooms: (edits[planId] && edits[planId].rooms) ? edits[planId].rooms.length : 0
	};
}

return baseclass.extend({
	coverageEnabled: coverageEnabled,
	setCoverageEnabled: setCoverageEnabled,
	exportState: exportState,
	getView3D: getView3D,
	setView3D: setView3D,
	getView3DCamera: getView3DCamera,
	setView3DCamera: setView3DCamera,
	resetView3DCamera: resetView3DCamera,
	listView3DPresets: listView3DPresets,
	applyView3DPreset: applyView3DPreset,
	computeIsoMatrix: computeIsoMatrix,
	isoMatrix: isoMatrix,
	isoMatrixStr: isoMatrixStr,
	projectPoint: projectPoint,
	listFloors: listFloors,
	getActiveFloor: getActiveFloor,
	getActiveFloorIndex: getActiveFloorIndex,
	setActiveFloor: setActiveFloor,
	addFloor: addFloor,
	replaceFloors: replaceFloors,
	getFloorMerge: getFloorMerge,
	setFloorMerge: setFloorMerge,
	adjustFloorCount: adjustFloorCount,
	updateFloor: updateFloor,
	removeFloor: removeFloor,
	slabAttenuationDb: slabAttenuationDb,
	listSlabOptions: listSlabOptions,
	listWallMaterials: listWallMaterials,
	importState: importState,
	listTemplateCategories: listTemplateCategories,
	listTemplates: listTemplates,
	getTemplate: getTemplate,
	safeSvgNode: safeSvgNode,
	safeSvgHref: safeSvgHref,
	normalizeRoom: normalizeRoom,
	planUndo: planUndo,
	planRedo: planRedo,
	planCanUndo: planCanUndo,
	planCanRedo: planCanRedo,
	setPlanCalibration: setPlanCalibration,
	clearPlanCalibration: clearPlanCalibration,
	getPlanCalib: getPlanCalib,
	getEffectivePpm: getEffectivePpm,
	svgPlanPoint: svgPlanPoint,
	getLayoutMode: getLayoutMode,
	setLayoutMode: setLayoutMode,
	getPlanId: getPlanId,
	setPlanId: setPlanId,
	buildPlanById: buildPlanById,
	getActivePlan: getActivePlan,
	parseImageDimensions: parseImageDimensions,
	isImageSizeWithinLimits: isImageSizeWithinLimits,
	IMPORT_IMAGE_TARGET_LEN: IMPORT_IMAGE_TARGET_LEN,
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
	assignRoomTones: assignRoomTones,
	roomsShareWall: roomsShareWall,
	setPersistHandler: setPersistHandler,
	hasPendingPersist: hasPendingPersist,
	hydrateStore: hydrateStore,
	storeGet: storeGet,
	storeSet: storeSet,
	storeRemove: storeRemove
});
