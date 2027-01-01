// SPDX-License-Identifier: GPL-2.0-only
'use strict';
'require baseclass';
'require zmesh.floorplan as floorplan';
'require zmesh.signal_ie as signal_ie';

/*
 * Original, procedurally generated Wi-Fi coverage heat map for the ZMesh
 * floor plan.  PR #669 computed the heat field from transmit power alone;
 * this 802.11s extension calibrates each source using Associated Stations IE
 * SNR (client-facing coverage) or Signal Strength IE SNR (Mesh backhaul links)
 * and falls back to transmit power when IEs are missing, invalid or fail to
 * parse.  The heat field is rendered on a small offscreen canvas as a PNG data
 * URL; no third-party images, fonts, map data or reference artwork are used.
 *
 * The layer is strictly optional and read-only: it never changes Mesh pairing,
 * radio settings, or saved floor plan data.
 */

var ENABLED_KEY = 'zmesh.fp.coverage.v1';
var SVG_NS = 'http://www.w3.org/2000/svg';
var GRID_W = 160;
var MIN_DBM = 1;
var MAX_DBM = 30;
var LEVEL_DBM = { high: 20, middle: 15, low: 10 };
/* Bounded LRU of rasterised PNG fields: avoids re-rasterising when alternating
 * between two plan states (e.g. editor preview vs. live view) while keeping
 * memory bounded to a few small data URLs. */
var HEAT_CACHE_MAX = 4;
var heatCache = [];
var gradSeq = 0;
var SAFE_ATTR = /^[a-zA-Z][a-zA-Z0-9:_-]*$/;
var SAFE_DATA_URL = /^data:image\/png;base64,[A-Za-z0-9+/=]+$/;

/* Red = strongest, matching the familiar "hot spot" convention. */
var STOPS = [
	{ rssi: -42, rgb: [ 239, 68, 68 ] },
	{ rssi: -50, rgb: [ 249, 115, 22 ] },
	{ rssi: -58, rgb: [ 250, 204, 21 ] },
	{ rssi: -68, rgb: [ 34, 197, 94 ] },
	{ rssi: -80, rgb: [ 56, 189, 248 ] }
];

function storage() {
	try {
		return window.localStorage;
	} catch (e) {
		return null;
	}
}

function getEnabled() {
	var st = storage();
	if (!st)
		return false;
	try {
		return st.getItem(ENABLED_KEY) === '1';
	} catch (e) {
		return false;
	}
}

function setEnabled(on) {
	var st = storage();
	if (!st)
		return false;
	try {
		if (on)
			st.setItem(ENABLED_KEY, '1');
		else
			st.removeItem(ENABLED_KEY);
		return true;
	} catch (e) {
		return false;
	}
}

function num(v) {
	if (v === null || v === undefined || v === '' || typeof v === 'boolean' || typeof v === 'symbol')
		return null;
	try {
		var n = Number(v);
		return isFinite(n) ? n : null;
	} catch (e) {
		return null;
	}
}

function clamp(v, lo, hi) {
	return Math.min(hi, Math.max(lo, v));
}

/* Defense in depth: reuse the shared SVG attribute whitelist and keep this
 * overlay restricted to rasterised PNG data URLs for href values. */
function svgNode(tag, attrs, children) {
	var clean = {};
	Object.keys(attrs || {}).forEach(function(k) {
		if ((k === 'href' || k === 'xlink:href') && !SAFE_DATA_URL.test(String(attrs[k] == null ? '' : attrs[k])))
			return;
		clean[k] = attrs[k];
	});
	if (floorplan && typeof floorplan.safeSvgNode === 'function')
		return floorplan.safeSvgNode(tag, clean, children, document);
	var el = document.createElementNS(SVG_NS, tag);
	Object.keys(clean).forEach(function(k) {
		var val = clean[k];
		if (val === null || val === undefined || !SAFE_ATTR.test(k) || /^on/i.test(k))
			return;
		el.setAttribute(k, String(val));
	});
	(children || []).forEach(function(ch) {
		if (ch)
			el.appendChild(ch);
	});
	return el;
}

function textNode(txt, attrs) {
	var el = svgNode('text', attrs || {}, []);
	/* textContent avoids any HTML/SVG markup interpretation of custom names */
	el.textContent = String(txt == null ? '' : txt);
	return el;
}

/* SVG <title> must contain plain text, not a nested <text> element. */
function titleNode(txt) {
	var el = svgNode('title', {}, []);
	el.textContent = String(txt == null ? '' : txt);
	return el;
}

/* Strip C0 controls, bidi overrides and zero-width format characters so a
 * custom room/peer label cannot visually spoof another label or tooltip. */
function safeLabel(s, maxLen) {
	return String(s == null ? '' : s)
		.replace(/[\u0000-\u001f\u007f\u200b-\u200f\u202a-\u202e\u2066-\u2069\ufeff]/g, '')
		.slice(0, maxLen || 40);
}

function nodeKey(n, idx) {
	return String(n && (n.__topoNodeKey || n.node_id || n.al_mac || n.br_mac || n.hostname || ('n' + idx))).slice(0, 96);
}

function hasOwn(obj, key) {
	return obj !== null && typeof obj === 'object' &&
		Object.prototype.hasOwnProperty.call(obj, key);
}

function pointOf(map, key) {
	if (!hasOwn(map, key))
		return null;
	var p = map[key];
	if (!p || num(p.x) === null || num(p.y) === null)
		return null;
	return { x: +p.x, y: +p.y };
}

/*
 * Only paired, online, non-isolated routers with a usable effective power
 * reading contribute to the coverage field.  An empty result means the
 * coverage map must not be displayed at all.
 */
function extractSources(nodes, placements, plan) {
	var tel = signal_ie.collectTelemetry(nodes, placements, plan);
	return tel.sources;
}

/* Single source of truth for pixels-per-meter, shared with signal_ie. */
function planPpm(plan) {
	return signal_ie.planPpm(plan);
}

function roomForPoint(plan, x, y, W, H) {
	if (!plan || !Array.isArray(plan.rooms))
		return null;
	var px = num(x), py = num(y);
	if (px === null || py === null)
		return null;
	for (var i = 0; i < plan.rooms.length; i++) {
		var r = plan.rooms[i];
		var rx = num(r.x), ry = num(r.y), rw = num(r.w), rh = num(r.h);
		if (rx === null || ry === null || rw === null || rh === null || rw <= 0 || rh <= 0)
			continue;
		if (px >= rx && px <= rx + rw && py >= ry && py <= ry + rh)
			return r;
	}
	return null;
}

function colorForRssi(rssi) {
	if (rssi >= STOPS[0].rssi)
		return STOPS[0].rgb;
	for (var i = 1; i < STOPS.length; i++) {
		if (rssi >= STOPS[i].rssi) {
			var a = STOPS[i - 1], b = STOPS[i];
			var t = (rssi - a.rssi) / (b.rssi - a.rssi);
			return [
				Math.round(a.rgb[0] + (b.rgb[0] - a.rgb[0]) * t),
				Math.round(a.rgb[1] + (b.rgb[1] - a.rgb[1]) * t),
				Math.round(a.rgb[2] + (b.rgb[2] - a.rgb[2]) * t)
			];
		}
	}
	return STOPS[STOPS.length - 1].rgb;
}

function signalAt(plan, sources, x, y, ppm, srcRoomIds, srcRooms) {
	var best = -120;
	for (var i = 0; i < sources.length; i++) {
		var s = sources[i];
		var dx = (x - s.x) / ppm, dy = (y - s.y) / ppm;
		var dM = Math.sqrt(dx * dx + dy * dy);
		var roomId = srcRoomIds[i];
		var loss = signal_ie.pathLoss(dM, !!(roomId && !srcRooms[i]));
		var rssi = s.power - loss;
		if (rssi > best)
			best = rssi;
	}
	return best;
}

function rasterize(plan, sources, W, H) {
	if (typeof document === 'undefined')
		return null;
	var canvas = document.createElement('canvas');
	var cw = GRID_W;
	var ch = clamp(Math.round(GRID_W * H / W), 24, 200);
	canvas.width = cw;
	canvas.height = ch;
	var ctx = canvas.getContext && canvas.getContext('2d');
	if (!ctx)
		return null;
	var img = ctx.createImageData(cw, ch);
	var data = img.data;
	var ppm = planPpm(plan);
	/* Pre-parse room boxes once; each raster row then scans only rooms whose
	 * vertical span intersects that row instead of all rooms per pixel. */
	var boxes = [];
	if (Array.isArray(plan.rooms)) {
		for (var ri = 0; ri < plan.rooms.length; ri++) {
			var rm = plan.rooms[ri];
			var rx = num(rm.x), ry = num(rm.y), rw = num(rm.w), rh = num(rm.h);
			if (rx === null || ry === null || rw === null || rh === null || rw <= 0 || rh <= 0)
				continue;
			boxes.push({ room: rm, x1: rx, y1: ry, x2: rx + rw, y2: ry + rh });
		}
	}
	var hasRooms = boxes.length > 0;
	var srcRooms = [], srcRoomIds = [];
	for (var i = 0; i < sources.length; i++) {
		var srm = roomForPoint(plan, sources[i].x, sources[i].y, W, H);
		srcRooms.push(srm);
		srcRoomIds.push(srm ? srm.id : '');
	}
	for (var py = 0; py < ch; py++) {
		var y = (py + 0.5) * H / ch;
		var rowBoxes = [];
		for (var bi = 0; bi < boxes.length; bi++) {
			if (y >= boxes[bi].y1 && y <= boxes[bi].y2)
				rowBoxes.push(boxes[bi]);
		}
		for (var px = 0; px < cw; px++) {
			var x = (px + 0.5) * W / cw;
			if (hasRooms) {
				var inRoom = false;
				for (var rj = 0; rj < rowBoxes.length; rj++) {
					if (x >= rowBoxes[rj].x1 && x <= rowBoxes[rj].x2) {
						inRoom = true;
						break;
					}
				}
				if (!inRoom)
					continue;
			} else if (x < 8 || x > W - 8 || y < 8 || y > H - 8) {
				continue;
			}
			var rssi = signalAt(plan, sources, x, y, ppm, srcRoomIds, srcRooms);
			var rgb = colorForRssi(rssi);
			var idx = (py * cw + px) * 4;
			data[idx] = rgb[0];
			data[idx + 1] = rgb[1];
			data[idx + 2] = rgb[2];
			data[idx + 3] = Math.round(255 * clamp(0.40 + (rssi + 90) / 60, 0.38, 0.76));
		}
	}
	ctx.putImageData(img, 0, 0);
	try {
		return canvas.toDataURL('image/png');
	} catch (e) {
		return null;
	}
}

function gradeForRssi(rssi) {
	if (rssi >= -50)
		return { key: 'excellent', label: _('Excellent'), color: '#dc2626' };
	if (rssi >= -65)
		return { key: 'good', label: _('Good'), color: '#ea580c' };
	return { key: 'poor', label: _('Poor'), color: '#0d9488' };
}

function rssiForRoom(plan, rm, sources, ppm, srcRoomIds, srcRooms) {
	var pts = [
		[ rm.x + rm.w * 0.32, rm.y + rm.h * 0.40 ],
		[ rm.x + rm.w * 0.50, rm.y + rm.h * 0.50 ],
		[ rm.x + rm.w * 0.68, rm.y + rm.h * 0.60 ]
	];
	var sum = 0;
	for (var i = 0; i < pts.length; i++)
		sum += signalAt(plan, sources, pts[i][0], pts[i][1], ppm, srcRoomIds, srcRooms);
	return sum / pts.length;
}

function wifiGlyph(x, y, color, scale) {
	var g = svgNode('g', {
		'class': 'zmesh-fp-cov-wifi',
		'transform': 'translate(' + x + ',' + y + ')' + (scale ? (' scale(' + scale + ')') : ''),
		'fill': 'none',
		'stroke': color,
		'stroke-width': 1.6,
		'stroke-linecap': 'round',
		'pointer-events': 'none'
	}, [
		svgNode('path', { 'd': 'M -6 2.5 A 8.5 8.5 0 0 1 6 2.5' }),
		svgNode('path', { 'd': 'M -3.7 5.1 A 5.2 5.2 0 0 1 3.7 5.1' }),
		svgNode('circle', { 'cx': 0, 'cy': 7.6, 'r': 1, 'fill': color, 'stroke': 'none' })
	]);
	return g;
}

function badgeGeom(rm, grade, W, H) {
	var compact = (rm.w < 88 || rm.h < 56);
	if (compact && (rm.w < 46 || rm.h < 26))
		return null;
	var bw = compact ? (grade.label.length > 6 ? 50 : 40) : (grade.label.length > 6 ? 78 : 56);
	var bh = compact ? 18 : 22;
	var bx = clamp(rm.x + rm.w - bw - (compact ? 4 : 8), rm.x + 3, W - bw - 4);
	var dispName = String(floorplan.roomDisplayName(rm) || '');
	var nameW = 0;
	for (var ni = 0; ni < dispName.length; ni++)
		nameW += /[\u2e80-\u9fff\uff00-\uffef]/.test(dispName.charAt(ni)) ? 11 : 9;
	var lower = compact || (rm.w < nameW + bw + 32) || (rm.w < 200);
	var by = clamp(lower ? (rm.y + rm.h - bh - (compact ? 4 : 8)) : (rm.y + 8), 4, H - bh - 4);
	return { compact: compact, bw: bw, bh: bh, bx: bx, by: by };
}

function applyBadgeGeom(g, rm, grade, geom) {
	var compact = geom.compact;
	g.setAttribute('class', 'zmesh-fp-cov-badge' + (compact ? ' is-compact' : ''));
	g.setAttribute('data-grade', grade.key);
	var rect = g.querySelector('.zmesh-fp-cov-badge-bg');
	if (rect) {
		rect.setAttribute('x', geom.bx);
		rect.setAttribute('y', geom.by);
		rect.setAttribute('width', geom.bw);
		rect.setAttribute('height', geom.bh);
		rect.setAttribute('rx', Math.round(geom.bh / 2));
	}
	var wifi = g.querySelector('.zmesh-fp-cov-wifi');
	if (wifi) {
		wifi.setAttribute('transform', 'translate(' + (geom.bx + (compact ? 10 : 14)) + ',' +
			(geom.by + (compact ? 8 : 10)) + ')' + (compact ? ' scale(0.72)' : ''));
		wifi.setAttribute('stroke', grade.color);
		var circ = wifi.querySelector('circle');
		if (circ)
			circ.setAttribute('fill', grade.color);
	}
	var txt = g.querySelector('.zmesh-fp-cov-badge-text');
	if (txt) {
		txt.textContent = grade.label;
		txt.setAttribute('x', geom.bx + (compact ? 20 : 26));
		txt.setAttribute('y', geom.by + (compact ? 12 : 14.5));
		txt.setAttribute('font-size', compact ? 8.5 : 10.5);
	}
	var ttl = g.querySelector('title');
	if (ttl)
		ttl.textContent = safeLabel(rm.name, 40);
}

function buildBadge(rm, grade, W, H) {
	var geom = badgeGeom(rm, grade, W, H);
	if (!geom)
		return null;
	var g = svgNode('g', {
		'class': 'zmesh-fp-cov-badge' + (geom.compact ? ' is-compact' : ''),
		'data-room-id': rm.id,
		'data-grade': grade.key,
		'pointer-events': 'none'
	}, [
		svgNode('rect', {
			'x': geom.bx, 'y': geom.by, 'width': geom.bw, 'height': geom.bh,
			'rx': Math.round(geom.bh / 2),
			'class': 'zmesh-fp-cov-badge-bg'
		}),
		wifiGlyph(geom.bx + (geom.compact ? 10 : 14), geom.by + (geom.compact ? 8 : 10),
			grade.color, geom.compact ? 0.72 : 1),
		textNode(grade.label, {
			'x': geom.bx + (geom.compact ? 20 : 26), 'y': geom.by + (geom.compact ? 12 : 14.5),
			'class': 'zmesh-fp-cov-badge-text',
			'font-size': geom.compact ? 8.5 : 10.5,
			'font-weight': 700
		})
	]);
	g.appendChild(titleNode(safeLabel(rm.name, 40)));
	return g;
}

/* Reuse badge DOM nodes across refreshes: only changed attributes/text are
 * touched when link or calibration telemetry updates the overlay. */
function updateBadgeGroup(group, specs, gradId) {
	var byId = Object.create(null);
	Array.prototype.slice.call(group.childNodes).forEach(function(ch) {
		var id = (ch.getAttribute && ch.getAttribute('data-room-id')) || '';
		if (id && !byId[id])
			byId[id] = ch;
	});
	var legend = group.querySelector('.zmesh-fp-cov-legend');
	var keep = Object.create(null);
	specs.forEach(function(spec) {
		var rm = spec.room;
		var geom = badgeGeom(rm, spec.grade, spec.W, spec.H);
		if (!geom)
			return;
		var id = String(rm.id == null ? '' : rm.id);
		keep[id] = true;
		var g = byId[id];
		if (g)
			applyBadgeGeom(g, rm, spec.grade, geom);
		else {
			g = buildBadge(rm, spec.grade, spec.W, spec.H);
			if (g)
				group.insertBefore(g, legend || null);
		}
	});
	Array.prototype.slice.call(group.childNodes).forEach(function(ch) {
		var id = (ch.getAttribute && ch.getAttribute('data-room-id')) || '';
		if (id && !keep[id] && ch.parentNode)
			ch.parentNode.removeChild(ch);
	});
	if (legend) {
		var grad = legend.querySelector('linearGradient');
		if (grad && grad.getAttribute('id') !== gradId)
			grad.setAttribute('id', gradId);
		var swatch = legend.querySelector('[data-cov-swatch]');
		if (swatch)
			swatch.setAttribute('fill', 'url(#' + gradId + ')');
	}
}

function buildLegend(W, H, gradId) {
	var lw = 150, lh = 26;
	var lx = Math.max(10, W - lw - 14), ly = Math.max(10, H - lh - 12);
	/* Unique per SVG instance so multiple floor plans on one page never
	 * collide on a fixed gradient id. */
	gradId = gradId || ('zmeshFpCovScale' + (++gradSeq));
	var defs = svgNode('defs', {});
	var grad = svgNode('linearGradient', { 'id': gradId, 'x1': '0%', 'y1': '0%', 'x2': '100%', 'y2': '0%' }, [
		svgNode('stop', { 'offset': '0%', 'stop-color': '#ef4444' }),
		svgNode('stop', { 'offset': '35%', 'stop-color': '#facc15' }),
		svgNode('stop', { 'offset': '70%', 'stop-color': '#22c55e' }),
		svgNode('stop', { 'offset': '100%', 'stop-color': '#38bdf8' })
	]);
	defs.appendChild(grad);
	var g = svgNode('g', { 'class': 'zmesh-fp-cov-legend', 'pointer-events': 'none' }, [
		defs,
		svgNode('rect', {
			'x': lx, 'y': ly, 'width': lw, 'height': lh, 'rx': 13,
			'class': 'zmesh-fp-cov-legend-bg'
		}),
		textNode(_('Weak'), { 'x': lx + 10, 'y': ly + 16.5, 'class': 'zmesh-fp-cov-legend-text', 'font-size': 9.5 }),
		svgNode('rect', {
			'x': lx + 34, 'y': ly + 9, 'width': 74, 'height': 8, 'rx': 4,
			'data-cov-swatch': '1',
			'fill': 'url(#' + gradId + ')'
		}),
		textNode(_('Strong'), { 'x': lx + 114, 'y': ly + 16.5, 'class': 'zmesh-fp-cov-legend-text', 'font-size': 9.5 })
	]);
	return g;
}

/* Length-prefixed encoding prevents delimiter collisions when an untrusted
 * node key, room id or label contains '|' or '>'. */
function enc(s) {
	var str = String(s == null ? '' : s);
	return str.length + ':' + str;
}

var placementKeys = { obj: null, keys: null };
function sortedKeys(map) {
	if (!map || typeof map !== 'object')
		return [];
	if (placementKeys.obj === map && placementKeys.keys)
		return placementKeys.keys;
	var keys = Object.keys(map).sort();
	placementKeys = { obj: map, keys: keys };
	return keys;
}

function baseSignature(plan, sources, placements) {
	var parts = [
		enc(plan && plan.id), enc(plan && plan.width), enc(plan && plan.height),
		Math.round(planPpm(plan) * 100)
	];
	if (Array.isArray(plan && plan.rooms))
		plan.rooms.forEach(function(r) {
			parts.push(enc(r.id) + ':' + enc(r.x) + ',' + enc(r.y) + ',' + enc(r.w) + ',' + enc(r.h) +
				':m' + enc(num(r.mw)));
		});
	sources.forEach(function(s) {
		parts.push(enc(s.key) + ':' + enc(s.power) + ':' + enc(s.source) + ':' +
			enc(s.snrSamples) + ':' + enc(s.bands) +
			':' + Math.round(s.x * 10) + ',' + Math.round(s.y * 10));
	});
	sortedKeys(placements).forEach(function(k) {
		var p = pointOf(placements, k);
		if (p)
			parts.push('p:' + enc(k) + ':' + Math.round(p.x * 10) + ',' + Math.round(p.y * 10));
	});
	return parts.join('|');
}

function heatGet(sig) {
	for (var i = 0; i < heatCache.length; i++) {
		if (heatCache[i].sig === sig)
			return heatCache[i].url;
	}
	return null;
}

function heatPut(sig, url) {
	if (!SAFE_DATA_URL.test(url))
		return false;
	for (var i = 0; i < heatCache.length; i++) {
		if (heatCache[i].sig === sig) {
			heatCache.splice(i, 1);
			break;
		}
	}
	heatCache.unshift({ sig: sig, url: url });
	if (heatCache.length > HEAT_CACHE_MAX)
		heatCache.length = HEAT_CACHE_MAX;
	return true;
}

/* Mesh link SNR must invalidate the overlay even when calibrated node power
 * is unchanged; baseSignature intentionally omits links & display names so a
 * link-only or rename update does not re-rasterise the PNG field. */
function signature(plan, sources, placements, includeNames, links, heatSig) {
	var parts = [ heatSig !== undefined ? heatSig : baseSignature(plan, sources, placements) ];
	if (includeNames && Array.isArray(plan && plan.rooms))
		plan.rooms.forEach(function(r) {
			parts.push('n:' + enc(r.id) + ':' + enc(safeLabel(floorplan.roomDisplayName(r), 40)));
		});
	if (links)
		links.forEach(function(l) {
			parts.push('l:' + enc(l.key) + '>' + enc(l.toKey) + ':' +
				(l.snr === null ? 'f' : Math.round(l.snr * 10) / 10) + ':' +
				enc(l.source) + ':' + Math.round(l.loss) + ':' + enc(l.fallbackPower));
		});
	return parts.join('|');
}

function setAttrs(el, attrs) {
	Object.keys(attrs).forEach(function(k) {
		var val = attrs[k];
		var s = (val === null || val === undefined) ? null : String(val);
		if (!SAFE_ATTR.test(k) || /^on/i.test(k))
			return;
		if ((k === 'href' || k === 'xlink:href') && s !== null && !SAFE_DATA_URL.test(s))
			return;
		if (s === null) {
			if (typeof el.removeAttribute === 'function')
				el.removeAttribute(k);
			else if (el.attrs)
				delete el.attrs[k];
		} else if (el.getAttribute(k) !== s) {
			el.setAttribute(k, s);
		}
	});
}

function firstChildByTag(parent, tag) {
	var kids = parent.children || [];
	for (var i = 0; i < kids.length; i++)
		if (kids[i].tag === tag)
			return kids[i];
	return null;
}

/* Mesh backhaul links: Signal Strength IE SNR priority, power fallback. */
function linkSpec(l, placements) {
	var a = pointOf(placements, l.from);
	var b = pointOf(placements, l.toKey) || pointOf(placements, l.to);
	if (!a || !b)
		return null;
	/* Fall back to transmit-power based link budget when IE SNR is absent. */
	var snr = l.snr;
	if (snr === null) {
		var est = (l.fallbackPower === null) ? null :
			(l.fallbackPower - l.loss - (l.noise || signal_ie.NOISE_DEFAULT));
		snr = (est === null || !isFinite(est)) ? null : clamp(Math.round(est * 10) / 10, 0, 90);
	}
	var grade = signal_ie.snrGrade(snr);
	var gradeLabel = _(grade.labelKey);
	var sourceLabel = (l.source === signal_ie.SOURCE_SIGNAL) ? _('Signal Strength IE') :
		(l.source === signal_ie.SOURCE_NL80211) ? _('measured signal strength (nl80211)') :
		_('power fallback');
	var key = String(l.key == null ? '' : l.key);
	var mx = (a.x + b.x) / 2, my = (a.y + b.y) / 2;
	return {
		key: key,
		lineAttrs: {
			'x1': a.x, 'y1': a.y, 'x2': b.x, 'y2': b.y,
			'stroke': grade.color,
			'stroke-width': grade.key === 'unknown' ? 2 : (grade.key === 'excellent' ? 5 : 3.5),
			'stroke-linecap': 'round',
			'stroke-dasharray': grade.key === 'unknown' ? '6 5' : null,
			'opacity': 0.85,
			'data-link': key,
			'data-source': l.source,
			'data-snr': snr === null ? '' : Math.round(snr * 10) / 10
		},
		title: safeLabel(key, 40) + ' · ' + gradeLabel +
			(snr === null ? '' : (' · ' + Math.round(snr) + ' dB')) +
			' · ' + sourceLabel,
		badge: (snr === null) ? null : {
			'x': mx - 21, 'y': my - 10, 'stroke': grade.color,
			'text': Math.round(snr) + 'dB', 'mx': mx, 'my': my
		}
	};
}

function buildLinkOverlay(links, placements) {
	var g = svgNode('g', {
		'class': 'zmesh-fp-coverage-links',
		'role': 'group',
		'aria-label': _('Mesh backhaul link signal strength'),
		'pointer-events': 'none'
	});
	(links || []).forEach(function(l) {
		var sp = linkSpec(l, placements);
		if (!sp)
			return;
		var line = svgNode('line', sp.lineAttrs);
		line.appendChild(titleNode(sp.title));
		g.appendChild(line);
		if (sp.badge) {
			var b = sp.badge;
			g.appendChild(svgNode('g', {
				'class': 'zmesh-fp-cov-link-badge',
				'data-link-badge': sp.key,
				'pointer-events': 'none'
			}, [
				svgNode('rect', {
					'x': b.x, 'y': b.y, 'width': 42, 'height': 18, 'rx': 9,
					'fill': 'rgba(15,23,42,0.82)', 'stroke': b.stroke, 'stroke-width': 1.2
				}),
				textNode(b.text, {
					'x': b.mx, 'y': b.my + 2.5, 'text-anchor': 'middle',
					'fill': '#ffffff', 'font-size': 10, 'font-weight': 700
				})
			]));
		}
	});
	return g;
}

/* Reuse <line>/<g> badge nodes by data-link instead of rebuilding the whole
 * link overlay on every signal or placement update. */
function updateLinkOverlay(group, links, placements) {
	var byKey = Object.create(null);
	var nodes = Array.prototype.slice.call(group.childNodes || []);
	nodes.forEach(function(ch) {
		var key = (ch.getAttribute && ch.getAttribute('data-link')) || '';
		if (key && ch.tag === 'line' && !byKey[key])
			byKey[key] = { line: ch, badge: null };
	});
	nodes.forEach(function(ch) {
		var key = (ch.getAttribute && ch.getAttribute('data-link-badge')) || '';
		if (key && byKey[key])
			byKey[key].badge = ch;
	});
	var keep = Object.create(null);
	(links || []).forEach(function(l) {
		var sp = linkSpec(l, placements);
		if (!sp)
			return;
		keep[sp.key] = true;
		var entry = byKey[sp.key];
		var line = entry ? entry.line : null;
		if (line) {
			setAttrs(line, sp.lineAttrs);
			var title = firstChildByTag(line, 'title');
			if (title) {
				if (title.textContent !== sp.title)
					title.textContent = sp.title;
			} else {
				line.appendChild(titleNode(sp.title));
			}
		} else {
			line = svgNode('line', sp.lineAttrs);
			line.appendChild(titleNode(sp.title));
			group.appendChild(line);
		}
		var badge = entry ? entry.badge : null;
		if (!sp.badge) {
			if (badge && badge.parentNode)
				badge.parentNode.removeChild(badge);
			return;
		}
		var b = sp.badge;
		if (badge) {
			var rect = firstChildByTag(badge, 'rect');
			var txt = firstChildByTag(badge, 'text');
			if (rect)
				setAttrs(rect, { 'x': b.x, 'y': b.y, 'stroke': b.stroke });
			if (txt) {
				setAttrs(txt, { 'x': b.mx, 'y': b.my + 2.5 });
				if (txt.textContent !== b.text)
					txt.textContent = b.text;
			}
		} else {
			badge = svgNode('g', {
				'class': 'zmesh-fp-cov-link-badge',
				'data-link-badge': sp.key,
				'pointer-events': 'none'
			}, [
				svgNode('rect', {
					'x': b.x, 'y': b.y, 'width': 42, 'height': 18, 'rx': 9,
					'fill': 'rgba(15,23,42,0.82)', 'stroke': b.stroke, 'stroke-width': 1.2
				}),
				textNode(b.text, {
					'x': b.mx, 'y': b.my + 2.5, 'text-anchor': 'middle',
					'fill': '#ffffff', 'font-size': 10, 'font-weight': 700
				})
			]);
			group.appendChild(badge);
		}
	});
	nodes.forEach(function(ch) {
		var lk = (ch.getAttribute && ch.getAttribute('data-link')) || '';
		var bk = (ch.getAttribute && ch.getAttribute('data-link-badge')) || '';
		if (ch.parentNode && (((lk && !keep[lk]) || (bk && !keep[bk])) || (!lk && !bk)))
			ch.parentNode.removeChild(ch);
	});
}

/* Returns { heat, badges, links, stats, sig, sources } or null when empty. */
function prepare(plan, nodes, placements, gradId) {
	if (!getEnabled() || !plan)
		return null;
	var tel = signal_ie.collectTelemetry(nodes, placements, plan);
	var sources = tel.sources;
	if (!sources.length)
		return null;
	var W = num(plan.width) || 1000, H = num(plan.height) || 680;
	var heatSig = baseSignature(plan, sources, placements);
	var dataUrl = heatGet(heatSig);
	if (!dataUrl) {
		dataUrl = rasterize(plan, sources, W, H);
		if (!dataUrl)
			return null;
		heatPut(heatSig, dataUrl);
	}
	var ppm = planPpm(plan);
	var srcRooms = [], srcRoomIds = [];
	for (var i = 0; i < sources.length; i++) {
		var rm = roomForPoint(plan, sources[i].x, sources[i].y, W, H);
		srcRooms.push(rm);
		srcRoomIds.push(rm ? rm.id : '');
	}
	var heat = svgNode('g', {
		'class': 'zmesh-fp-coverage-heat',
		'data-coverage': 'on',
		'role': 'img',
		'aria-label': _('Wi-Fi coverage heat map'),
		'pointer-events': 'none'
	}, [
		svgNode('image', {
			'x': 0, 'y': 0, 'width': W, 'height': H,
			'preserveAspectRatio': 'none',
			'href': dataUrl,
			'opacity': 0.88
		})
	]);
	var badges = svgNode('g', {
		'class': 'zmesh-fp-coverage-badges',
		'role': 'group',
		'aria-label': _('Room signal quality badges'),
		'pointer-events': 'none'
	});
	var badgeSpecs = [];
	if (Array.isArray(plan.rooms)) {
		plan.rooms.forEach(function(rm) {
			var rssi = rssiForRoom(plan, rm, sources, ppm, srcRoomIds, srcRooms);
			var grade = gradeForRssi(rssi);
			var badge = buildBadge(rm, grade, W, H);
			badgeSpecs.push({ room: rm, grade: grade, W: W, H: H });
			if (badge)
				badges.appendChild(badge);
		});
	}
	badges.appendChild(buildLegend(W, H, gradId));
	var linkOverlay = buildLinkOverlay(tel.links, placements);
	return {
		heat: heat,
		badges: badges,
		badgeSpecs: badgeSpecs,
		gradId: gradId,
		links: linkOverlay,
		linkRecords: tel.links,
		stats: tel.stats,
		sig: signature(plan, sources, placements, true, tel.links, heatSig),
		sources: sources
	};
}

/* Replace only the coverage layers inside an existing floor plan SVG. */
function refreshSvg(svg, plan, nodes, placements) {
	if (!svg || !svg.classList || !svg.classList.contains('zmesh-fp-svg'))
		return false;
	var prev = svg._zmeshCoverage || null;
	var gradId = svg._zmeshCovGradId || (svg._zmeshCovGradId = 'zmeshFpCovScale' + (++gradSeq));
	var next = prepare(plan, nodes, placements, gradId);
	var nextSig = next ? next.sig : '';
	if (prev && prev.sig === nextSig)
		return false;
	var existingBadges = svg.querySelector('.zmesh-fp-coverage-badges');
	var existingLinks = svg.querySelector('.zmesh-fp-coverage-links');
	Array.prototype.slice.call(svg.querySelectorAll('.zmesh-fp-coverage-heat, .zmesh-fp-coverage-badges, .zmesh-fp-coverage-links'))
		.forEach(function(el) {
			if (el !== existingBadges && el !== existingLinks && el.parentNode)
				el.parentNode.removeChild(el);
		});
	if (!next) {
		if (existingBadges && existingBadges.parentNode)
			existingBadges.parentNode.removeChild(existingBadges);
		if (existingLinks && existingLinks.parentNode)
			existingLinks.parentNode.removeChild(existingLinks);
		svg._zmeshCoverage = null;
		svg.classList.remove('has-coverage');
		return true;
	}
	svg.classList.add('has-coverage');
	var art = svg.querySelector('.zmesh-fp-art');
	if (art) {
		var afterFill = null;
		var firstLabel = null;
		Array.prototype.forEach.call(art.childNodes, function(ch) {
			var cls = (ch.getAttribute && ch.getAttribute('class')) || '';
			if (/zmesh-fp-roomfill/.test(cls))
				afterFill = ch;
			else if (!firstLabel && /zmesh-fp-label|zmesh-fp-area/.test(cls))
				firstLabel = ch;
		});
		if (afterFill)
			art.insertBefore(next.heat, afterFill.nextSibling);
		else if (firstLabel)
			art.insertBefore(next.heat, firstLabel);
		else
			art.appendChild(next.heat);
	} else {
		svg.insertBefore(next.heat, svg.firstChild);
	}
	var overlay = svg.querySelector('.zmesh-fp-rooms');
	var badgesGroup = existingBadges || next.badges;
	if (existingBadges)
		updateBadgeGroup(existingBadges, next.badgeSpecs, gradId);
	else if (overlay)
		svg.insertBefore(next.badges, overlay.nextSibling);
	else
		svg.appendChild(next.badges);
	if (existingLinks)
		updateLinkOverlay(existingLinks, next.linkRecords, placements);
	else
		svg.insertBefore(next.links, badgesGroup.nextSibling);
	svg._zmeshCoverage = next;
	return true;
}

if (typeof module !== 'undefined' && module.exports)
	module.exports = {
		getEnabled: getEnabled, setEnabled: setEnabled,
		extractSources: extractSources, prepare: prepare,
		refreshSvg: refreshSvg, signature: signature, signalAt: signalAt
	};
if (typeof baseclass !== 'undefined')
	return baseclass.extend({
		getEnabled: getEnabled,
		setEnabled: setEnabled,
		extractSources: extractSources,
		prepare: prepare,
		refreshSvg: refreshSvg,
		signature: signature,
		signalAt: signalAt
	});
