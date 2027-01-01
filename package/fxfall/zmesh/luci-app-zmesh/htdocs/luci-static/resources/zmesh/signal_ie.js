// SPDX-License-Identifier: GPL-2.0-only
'use strict';
'require baseclass';

/*
 * ZMesh 802.11s SNR telemetry and SNR-priority rendering primitives.
 *
 * This file is an additive module for PR #669 ("luci-app-zmesh: add optional
 * Wi-Fi coverage map to floor plan").  It keeps the coverage map strictly
 * read-only: no UCI, rpcd ACL or write transaction is touched.
 *
 * Standard measurement channel (IEEE 802.11 / nl80211, preferred in production):
 *   - Associated clients: hostapd/ubus `signal` (RSSI dBm) + nl80211 survey
 *     `noise` (dBm) -> measured SNR; exported as `assoc_snr` + `noise_dbm`.
 *   - 802.11s Mesh links: `iw dev <if> station dump` `signal` + survey `noise`
 *     -> measured SNR; exported as `mesh_links[].mesh_snr` + `noise_dbm`.
 *
 * Optional ZMesh private Vendor IE extension (NOT an IEEE 802.11s standard IE):
 *   Element ID = 221 (Vendor Specific)
 *   OUI(3) = 02:5A:4D (locally administered prototype OUI)
 *   Type(1) = 0x41 Associated Stations IE  |  0x42 Signal Strength IE
 *   Version(1) = 0x01
 *   Count(1)
 *   Associated Stations record (10 octets):
 *       STA MAC(6) | RSSI dBm(int8) | Noise dBm(int8) | SNR dB(uint8) | Flags(1)
 *   Signal Strength record (11 octets):
 *       Peer MP MAC(6) | RSSI dBm(int8) | Noise dBm(int8) | SNR dB(uint8)
 *       | LinkFlags(1) | TxPower dBm(int8)
 *
 * Resolution priority:
 *   - Associated clients -> Associated Stations IE SNR / measured nl80211 SNR
 *   - 802.11s Mesh links  -> Signal Strength IE SNR / measured nl80211 SNR
 *   - Missing / out-of-range / TLV-truncated / inconsistent -> transmit power
 *
 * All values are validated before use.  A malformed IE never aborts rendering
 * and never poisons a valid sample.
 */

var EID_VENDOR = 221;
var OUI = [ 0x02, 0x5a, 0x4d ];
var TYPE_ASSOC = 0x41;
var TYPE_SIGNAL = 0x42;
var IE_VERSION = 1;
var ASSOC_REC_LEN = 10;
var SIGNAL_REC_LEN = 11;
var HDR_LEN = 6; /* OUI(3) + Type(1) + Version(1) + Count(1) */

var SNR_MIN = 0;
var SNR_MAX = 90;
var RSSI_MIN = -110;
var RSSI_MAX = -10;
var NOISE_MIN = -110;
var NOISE_MAX = -40;
var CONSISTENCY_TOL = 3;
var POWER_MIN = 1;
var POWER_MAX = 30;
var NOISE_DEFAULT = -95;
var CALIBRATION_CLAMP_DB = 6;
var MIN_DBM = 1;
var MAX_DBM = 30;
var MAX_IE_BLOB_BYTES = 16384;
/* Hard budget per collectTelemetry() call: bounds main-thread work when a
 * peer reports an unexpectedly large client/link table. */
var MAX_TELEMETRY_BYTES = 524288;
var MAX_TELEMETRY_CLIENTS = 4096;
var MAX_TELEMETRY_LINKS = 512;
var LEVEL_DBM = { high: 20, middle: 15, low: 10 };

var SOURCE_ASSOC = 'associated_stations_ie';
var SOURCE_SIGNAL = 'signal_strength_ie';
var SOURCE_NL80211 = 'nl80211_snr';
var SOURCE_POWER = 'tx_power_fallback';
var SOURCE_CROSS_FLOOR = 'cross_floor_slab';

function t(s) {
	return (typeof _ === 'function') ? _(s) : s;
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

/* Accept only genuine octets; reject NaN, negatives, >255 and non-integers
 * before any TLV walk so untrusted RPC payloads cannot hang or poison math. */
function sanitizeBytes(input) {
	if (typeof ArrayBuffer !== 'undefined' && input instanceof ArrayBuffer)
		input = new Uint8Array(input);
	if (!Array.isArray(input) && !(typeof ArrayBuffer !== 'undefined' &&
	    ArrayBuffer.isView && ArrayBuffer.isView(input)))
		return null;
	var out = new Array(input.length);
	for (var i = 0; i < input.length; i++) {
		var v = input[i];
		if (typeof v !== 'number' || !isFinite(v) || v < 0 || v > 255 || Math.floor(v) !== v)
			return null;
		out[i] = v;
	}
	return out;
}

function clamp(v, lo, hi) {
	return Math.min(hi, Math.max(lo, v));
}

function lc(s) {
	return String(s == null ? '' : s).toLowerCase().replace(/[:-]/g, '');
}

function macString(bytes, off) {
	var out = [];
	for (var i = 0; i < 6; i++) {
		var b = bytes[off + i];
		out.push((b < 16 ? '0' : '') + b.toString(16));
	}
	return out.join(':');
}

function hexToBytes(hex) {
	if (typeof hex !== 'string')
		return null;
	var s = hex.replace(/[\s:]/g, '');
	if (!s.length || (s.length % 2) !== 0 || !/^[0-9a-fA-F]+$/.test(s))
		return null;
	var out = new Array(s.length / 2);
	for (var i = 0; i < out.length; i++)
		out[i] = parseInt(s.substr(i * 2, 2), 16);
	return out;
}

function bytesToHex(bytes) {
	return (bytes || []).map(function(b) {
		return ((b & 0xff) < 16 ? '0' : '') + (b & 0xff).toString(16);
	}).join('');
}

function readI8(b) {
	return b > 127 ? b - 256 : b;
}

/* Validate one decoded record; returns { ok, snr, rssi, noise, reason }.
 * IE octets carry integer SNR; structured nl80211 measurements allow 0.1 dB. */
function validateSnrRecord(rec, allowDecimal) {
	if (!rec || typeof rec !== 'object')
		return { ok: false, reason: 'missing_record' };
	var snr = num(rec.snr);
	var rssi = num(rec.rssi);
	var noise = num(rec.noise);
	if (snr === null || snr < SNR_MIN || snr > SNR_MAX)
		return { ok: false, reason: 'snr_out_of_range' };
	if (allowDecimal ? (Math.abs(snr * 10 - Math.round(snr * 10)) > 1e-6) : (Math.round(snr) !== snr))
		return { ok: false, reason: 'snr_non_integer' };
	if (rssi !== null && (rssi < RSSI_MIN || rssi > RSSI_MAX))
		return { ok: false, reason: 'rssi_out_of_range' };
	if (noise !== null && (noise < NOISE_MIN || noise > NOISE_MAX))
		return { ok: false, reason: 'noise_out_of_range' };
	if (rssi !== null && noise !== null &&
	    Math.abs(snr - (rssi - noise)) > CONSISTENCY_TOL)
		return { ok: false, reason: 'snr_rssi_noise_inconsistent' };
	return {
		ok: true,
		snr: snr,
		rssi: rssi,
		noise: noise === null ? NOISE_DEFAULT : noise,
		reason: null
	};
}

function parseVendorPayload(bytes, off, len, type, report, headerOnly) {
	if (len < HDR_LEN) {
		report.rejected.push({ type: type, offset: off, reason: 'ie_header_short' });
		return [];
	}
	if (bytes[off] !== OUI[0] || bytes[off + 1] !== OUI[1] || bytes[off + 2] !== OUI[2]) {
		report.rejected.push({ type: type, offset: off, reason: 'oui_mismatch' });
		return [];
	}
	if (bytes[off + 3] !== type) {
		report.rejected.push({ type: type, offset: off, reason: 'type_mismatch' });
		return [];
	}
	if (bytes[off + 4] !== IE_VERSION) {
		report.rejected.push({ type: type, offset: off, reason: 'version_unsupported' });
		return [];
	}
	var recLen = (type === TYPE_ASSOC) ? ASSOC_REC_LEN : SIGNAL_REC_LEN;
	var count = bytes[off + 5];
	var bodyLen = len - HDR_LEN;
	if (bodyLen !== count * recLen) {
		report.rejected.push({ type: type, offset: off, reason: 'record_length_mismatch' });
		return [];
	}
	/* When the caller only needs a bounded number of records (e.g. the first
	 * client entry in c.ies), TLV/OUI/length validation still runs in full but
	 * decoding individual records is skipped. */
	if (headerOnly)
		return [];
	var out = [];
	for (var i = 0; i < count; i++) {
		var p = off + HDR_LEN + i * recLen;
		var rec = {
			mac: macString(bytes, p),
			rssi: readI8(bytes[p + 6]),
			noise: readI8(bytes[p + 7]),
			snr: bytes[p + 8],
			flags: bytes[p + 9]
		};
		if (type === TYPE_SIGNAL)
			rec.txpower = readI8(bytes[p + 10]);
		var v = validateSnrRecord(rec);
		if (!v.ok) {
			report.rejected.push({ type: type, offset: p, reason: v.reason });
			continue;
		}
		rec.snr = v.snr;
		rec.rssi = v.rssi;
		rec.noise = v.noise;
		rec.valid = true;
		out.push(rec);
	}
	return out;
}

/*
 * `blob` may be:
 *   - a hex string of concatenated 802.11 IEs,
 *   - an array of octets,
 *   - null / undefined / '' (no telemetry),
 *   - an object with already-decoded `assoc` / `mesh` record arrays.
 */
function parseIeBlob(blob, opts) {
	var limits = opts || {};
	var assocLimit = limits.assocLimit === undefined ? Infinity : limits.assocLimit;
	var meshLimit = limits.meshLimit === undefined ? Infinity : limits.meshLimit;
	var report = {
		ok: true,
		assoc: [],
		mesh: [],
		rejected: [],
		ieCount: 0,
		reason: null
	};
	if (blob === null || blob === undefined || blob === '')
		return report;
	if (Array.isArray(blob) || (typeof ArrayBuffer !== 'undefined' &&
	    (blob instanceof ArrayBuffer || (ArrayBuffer.isView && ArrayBuffer.isView(blob)))) ||
	    typeof blob === 'string') {
		var bytes = typeof blob === 'string' ? hexToBytes(blob) : sanitizeBytes(blob);
		if (!bytes) {
			report.ok = false;
			report.reason = 'malformed_hex';
			return report;
		}
		if (bytes.length > MAX_IE_BLOB_BYTES) {
			report.ok = false;
			report.reason = 'blob_too_large';
			return report;
		}
		var pos = 0;
		while (pos < bytes.length) {
			if (pos + 2 > bytes.length) {
				report.ok = false;
				report.reason = 'tlv_header_truncated';
				report.rejected.push({ offset: pos, reason: report.reason });
				break;
			}
			var eid = bytes[pos];
			var len = bytes[pos + 1];
			var valOff = pos + 2;
			if (valOff + len > bytes.length) {
				report.ok = false;
				report.reason = 'tlv_value_truncated';
				report.rejected.push({ offset: pos, reason: report.reason });
				break;
			}
			report.ieCount++;
			/* Check the ZMesh OUI before dispatching on Type so unrelated
			 * vendor IEs are ignored instead of inflating rejection stats. */
			if (eid === EID_VENDOR && len >= 4 &&
			    bytes[valOff] === OUI[0] && bytes[valOff + 1] === OUI[1] && bytes[valOff + 2] === OUI[2]) {
				var t = bytes[valOff + 3];
				var target = null, cap = 0;
				if (t === TYPE_ASSOC) {
					target = report.assoc;
					cap = assocLimit;
				} else if (t === TYPE_SIGNAL) {
					target = report.mesh;
					cap = meshLimit;
				}
				if (target) {
					var recs = parseVendorPayload(bytes, valOff, len, t, report,
						target.length >= cap);
					for (var ri = 0; ri < recs.length && target.length < cap; ri++)
						target.push(recs[ri]);
				}
			}
			pos = valOff + len;
		}
		return report;
	}
	if (typeof blob === 'object') {
		function pick() {
			for (var i = 0; i < arguments.length; i++) {
				if (hasOwn(blob, arguments[i]))
					return blob[arguments[i]];
			}
			return undefined;
		}
		var groups = [
			[ pick('assoc', 'associated_stations', 'associated_stations_ie'), report.assoc, TYPE_ASSOC, assocLimit ],
			[ pick('mesh', 'signal_strength', 'signal_strength_ie'), report.mesh, TYPE_SIGNAL, meshLimit ]
		];
		groups.forEach(function(g) {
			if (!Array.isArray(g[0])) {
				if (g[0] !== undefined) {
					report.ok = false;
					report.rejected.push({ type: g[2], reason: 'structured_records_not_array' });
				}
				return;
			}
			for (var i = 0; i < g[0].length && g[1].length < g[3]; i++) {
				var raw = g[0][i];
				var v = validateSnrRecord(raw);
				if (!v.ok)
					report.rejected.push({ type: g[2], reason: v.reason });
				else
					g[1].push({
						mac: lc(raw.mac || raw.bssid || raw.peer_mac || ''),
						snr: v.snr,
						rssi: v.rssi,
						noise: v.noise,
						flags: num(raw.flags) || 0,
						valid: true
					});
			}
		});
		return report;
	}
	report.ok = false;
	report.reason = 'unsupported_blob_type';
	return report;
}

function median(values) {
	var s = [];
	for (var i = 0; i < values.length; i++) {
		var v = num(values[i]);
		if (v !== null)
			s.push(v);
	}
	if (!s.length)
		return null;
	s.sort(function(a, b) { return a - b; });
	var m = Math.floor(s.length / 2);
	return (s.length % 2) ? s[m] : (s[m - 1] + s[m]) / 2;
}

function radioPowerDb(rad) {
	if (!rad || rad.disabled)
		return null;
	var p = num(rad.txpower);
	if (p === null || p < MIN_DBM || p > MAX_DBM) {
		var lv = String(rad.power_level || '').toLowerCase().trim();
		p = hasOwn(LEVEL_DBM, lv) ? LEVEL_DBM[lv] : num(rad.cfg_txpower);
	}
	if (p === null || p < MIN_DBM || p > MAX_DBM)
		return null;
	return Math.round(p * 10) / 10;
}

function nodePower(n) {
	if (!n)
		return null;
	var radios = Array.isArray(n.radios) ? n.radios : [];
	var best = null;
	for (var i = 0; i < radios.length; i++) {
		var p = radioPowerDb(radios[i]);
		if (p !== null && (best === null || p > best))
			best = p;
	}
	if (best !== null)
		return best;
	var cfg = num(n.txpower);
	if (cfg === null)
		cfg = num(n.cfg_txpower);
	return (cfg !== null && cfg >= MIN_DBM && cfg <= MAX_DBM) ? cfg : null;
}

/* Path loss from PR #669 coverage.js, exposed for calibration consistency. */
function pathLoss(dM, wallPenalty) {
	var loss = 56 + 10 * 2.8 * Math.log10(Math.max(1, dM));
	if (wallPenalty)
		loss += 8;
	loss += Math.floor(dM / 2.5) * 3;
	return loss;
}

/* Exact byte size of an IE blob without decoding it; used for the telemetry
 * budget so a hostile RPC payload cannot inflate main-thread parsing time. */
function blobByteLength(blob) {
	if (!blob)
		return 0;
	if (typeof blob === 'string')
		return Math.floor(blob.replace(/[\s:]/g, '').length / 2);
	if (Array.isArray(blob) || (typeof ArrayBuffer !== 'undefined' &&
	    (blob instanceof ArrayBuffer || (ArrayBuffer.isView && ArrayBuffer.isView(blob)))))
		return Number(blob.byteLength !== undefined ? blob.byteLength : blob.length) || 0;
	if (typeof blob === 'object')
		return (Array.isArray(blob.assoc) ? blob.assoc.length : 0) * ASSOC_REC_LEN +
			(Array.isArray(blob.mesh) ? blob.mesh.length : 0) * SIGNAL_REC_LEN;
	return 0;
}

function distanceM(plan, a, b, ppm) {
	ppm = ppm || planPpm(plan);
	var dx = (a.x - b.x) / ppm, dy = (a.y - b.y) / ppm;
	return Math.sqrt(dx * dx + dy * dy);
}

var PPM_CACHE_MAX = 4;
var ppmCache = [];
function planPpm(plan) {
	var rooms = (plan && Array.isArray(plan.rooms)) ? plan.rooms : [];
	var area = num(plan && plan.area);
	for (var ci = 0; ci < ppmCache.length; ci++) {
		var hit = ppmCache[ci];
		if (hit.plan === plan && hit.rooms === rooms && hit.area === area) {
			if (ci > 0) {
				ppmCache.splice(ci, 1);
				ppmCache.unshift(hit);
			}
			return hit.value;
		}
	}
	var sum = 0, cnt = 0;
	for (var i = 0; i < rooms.length; i++) {
		var mw = num(rooms[i].mw), w = num(rooms[i].w);
		if (mw > 0 && w > 0) {
			sum += w / mw;
			cnt++;
		}
	}
	var value;
	if (cnt)
		value = clamp(sum / cnt, 40, 160);
	else if (area > 0 && plan.width > 0 && plan.height > 0)
		value = clamp(Math.sqrt((plan.width * plan.height) / area), 40, 160);
	else
		value = 70;
	ppmCache.unshift({ plan: plan, rooms: rooms, area: area, value: value });
	if (ppmCache.length > PPM_CACHE_MAX)
		ppmCache.length = PPM_CACHE_MAX;
	return value;
}

function roomForPoint(plan, x, y) {
	if (!plan || !Array.isArray(plan.rooms))
		return null;
	for (var i = 0; i < plan.rooms.length; i++) {
		var r = plan.rooms[i];
		if (x >= r.x && x <= r.x + r.w && y >= r.y && y <= r.y + r.h)
			return r;
	}
	return null;
}

function roomPenalty(plan, a, b) {
	var ra = roomForPoint(plan, a.x, a.y);
	var rb = roomForPoint(plan, b.x, b.y);
	return (ra && rb && ra.id !== rb.id) ? 1 : 0;
}

function calibratePower(snrSamples, fallbackPower) {
	var values = [];
	snrSamples.forEach(function(s) {
		/* P_eff = SNR + Noise + L(d), i.e. solve the path-loss equation for
		 * the equivalent radiated level implied by the measured IE SNR. */
		values.push(clamp(s.snr + s.noise + s.loss, POWER_MIN, POWER_MAX + CALIBRATION_CLAMP_DB));
	});
	var med = median(values);
	if (med === null || fallbackPower === null)
		return { power: fallbackPower, source: SOURCE_POWER, samples: 0 };
	var bounded = clamp(Math.round(med * 10) / 10,
		Math.max(POWER_MIN, fallbackPower - CALIBRATION_CLAMP_DB),
		Math.min(POWER_MAX + CALIBRATION_CLAMP_DB, fallbackPower + CALIBRATION_CLAMP_DB));
	return {
		power: Math.round(bounded * 10) / 10,
		source: (snrSamples.length ? 'ie' : SOURCE_POWER),
		samples: snrSamples.length
	};
}

/*
 * Build calibrated coverage sources and mesh link records.
 *
 * `nodes` is the dashboard `d.nodes` array; optional telemetry fields:
 *   node.ies                  hex string / byte array / decoded object (optional)
 *   node.noise_floor_dbm      measured noise floor (dBm, nl80211 survey)
 *   node.clients[]            { mac, signal, noise_dbm, assoc_snr, ies, x, y, room }
 *   node.mesh_links[]         { peer_mac, link_rssi_dbm, noise_dbm, mesh_snr, ies, x, y }
 *   node.link_rssi_dbm        controller-reported backhaul RSSI
 * `placements` maps node key -> { x, y } (same as PR #669 covPlacements()).
 */
var DEFAULT_POWER_ESTIMATE_DBM = 20;
var SLAB_ATTENUATION_DB = { concrete: 18, wood: 7, open: 1.5 };
var WALL_ATTENUATION_DB = { glass: 2.5, wood: 3, brick: 7, lowe: 10, concrete: 12 };

function slabAttenuationDb(material) {
	return Object.prototype.hasOwnProperty.call(SLAB_ATTENUATION_DB, material) ? SLAB_ATTENUATION_DB[material] : SLAB_ATTENUATION_DB.concrete;
}

/* Extra cross-floor loss (dB) for a node n floors away from the active floor. */
function crossFloorLossDb(floorDelta, slabMaterial) {
	var d = Number(floorDelta);
	if (!isFinite(d) || d === 0)
		return 0;
	return Math.abs(Math.round(d)) * slabAttenuationDb(slabMaterial);
}

/* ---- Wall material & ray-tracing indoor propagation model (original code) --
 * Material attenuation figures (dB) are factual RF propagation parameters for
 * common household materials, modelled after the ITU-R P.1238 order of
 * magnitude for 2.4 GHz vs 5 GHz bands. Geometry is computed by ray-wall
 * segment intersection with bounding-box rejection and door aperture lookup. */
var WALL_MATERIALS = {
	glass:    { '2.4G': 2.5, '5G': 4.0,  label: 'Glass window' },
	wood:     { '2.4G': 3.0, '5G': 5.0,  label: 'Timber / gypsum partition' },
	brick:    { '2.4G': 7.0, '5G': 10.0, label: 'Brick wall' },
	lowe:     { '2.4G': 10.0, '5G': 14.0, label: 'Low-E insulated glass' },
	concrete: { '2.4G': 17.0, '5G': 25.0, label: 'Reinforced concrete wall' },
	metal:    { '2.4G': 22.0, '5G': 28.0, label: 'Steel security door' }
};

function materialAttenuationDb(mat, band) {
	var m = WALL_MATERIALS[mat] || WALL_MATERIALS.brick;
	return (band === '2.4G') ? m['2.4G'] : m['5G'];
}

function normBandKey(band) {
	var s = (typeof band === 'string') ? band : String(band || '');
	return (s === '2.4G' || s === '2.4') ? '2.4G' : '5G';
}

/* Default wall material heuristics from room geometry/kind (override via
 * room.wallMaterial on either adjoining room). */
function defaultWallMat(plan, sideRoom, isOuter) {
	if (sideRoom && sideRoom.wallMaterial && WALL_MATERIALS[sideRoom.wallMaterial])
		return sideRoom.wallMaterial;
	if (isOuter)
		return 'concrete';
	if (sideRoom && (sideRoom.kind === 'bath' || sideRoom.kind === 'kitchen'))
		return 'brick';
	if (sideRoom && sideRoom.kind === 'balcony')
		return 'glass';
	return 'wood';
}

/* Wall segment model stored in flat numeric arrays for tight ray loops. */
var wallModelCache = (typeof WeakMap !== 'undefined') ? new WeakMap() : null;

function defaultSegMaterial(plan, sg) {
	if (sg.outer)
		return 'concrete';
	return 'wood';
}

/* Decompose rectangle room boundaries into non-overlapping elementary wall
 * intervals (planar edge subdivision). Unlike per-side endpoint dedup this
 * handles T-junctions and partial overlaps exactly: a shared boundary is never
 * emitted twice, and interior vs exterior is decided by whether rooms exist on
 * both sides of the wall rather than a brittle midpoint test. Adjacent
 * elementary pieces with the same adjoining rooms & material merge into runs. */
function planarWallRuns(rooms) {
	var valid = [];
	for (var i = 0; i < rooms.length; i++) {
		var rm = rooms[i];
		if (rm && isFinite(+rm.x) && isFinite(+rm.y) && +rm.w > 0 && +rm.h > 0)
			valid.push({ id: rm.id == null ? i : String(rm.id), x: +rm.x, y: +rm.y,
				w: +rm.w, h: +rm.h, kind: rm.kind || '', wallMaterial: rm.wallMaterial || '', room: rm });
	}
	var runs = [];
	function collectLine(horizontal, lineC) {
		var cs = [];
		for (var i = 0; i < valid.length; i++) {
			var r = valid[i];
			var onLine = horizontal ? (Math.abs(r.y - lineC) < 1e-3 || Math.abs(r.y + r.h - lineC) < 1e-3) :
				(Math.abs(r.x - lineC) < 1e-3 || Math.abs(r.x + r.w - lineC) < 1e-3);
			if (!onLine)
				continue;
			cs.push(horizontal ? r.x : r.y);
			cs.push(horizontal ? (r.x + r.w) : (r.y + r.h));
		}
		cs.sort(function(a, b) { return a - b; });
		var coords = [];
		for (var c = 0; c < cs.length; c++) {
			if (!coords.length || cs[c] - coords[coords.length - 1] > 1e-3)
				coords.push(cs[c]);
		}
		var pending = [];
		for (var k = 0; k + 1 < coords.length; k++) {
			var lo = coords[k], hi = coords[k + 1];
			if (hi - lo < 1)
				continue;
			var mid = (lo + hi) / 2;
			var sideA = [], sideB = [];
			for (var q = 0; q < valid.length; q++) {
				var o = valid[q];
				if (horizontal) {
					if (Math.abs(o.y + o.h - lineC) < 1e-3 && o.x < mid && mid < o.x + o.w)
						sideA.push(o); /* above */
					if (Math.abs(o.y - lineC) < 1e-3 && o.x < mid && mid < o.x + o.w)
						sideB.push(o); /* below */
				} else {
					if (Math.abs(o.x + o.w - lineC) < 1e-3 && o.y < mid && mid < o.y + o.h)
						sideA.push(o); /* left */
					if (Math.abs(o.x - lineC) < 1e-3 && o.y < mid && mid < o.y + o.h)
						sideB.push(o); /* right */
				}
			}
			if (!sideA.length && !sideB.length)
				continue;
			var outer = (sideA.length === 0 || sideB.length === 0);
			/* Pick reference room side orientation (mirrors original sides array). */
			var ref = sideB.length ? sideB[0] : sideA[0];
			var nx, ny, sign;
			if (horizontal) {
				/* below -> its top side runs +x with normal (0,-1); above -> bottom -x, (0,1). */
				sign = sideB.length ? 1 : -1;
				nx = 0; ny = sideB.length ? -1 : 1;
			} else {
				/* right -> its left side runs -y with normal (-1,0); left -> right +y, (1,0). */
				sign = sideB.length ? -1 : 1;
				nx = sideB.length ? -1 : 1; ny = 0;
			}
			var matOverride = '';
			for (var m = 0; m < sideA.length; m++)
				if (sideA[m].wallMaterial && WALL_MATERIALS[sideA[m].wallMaterial]) { matOverride = sideA[m].wallMaterial; break; }
			if (!matOverride)
				for (var m2 = 0; m2 < sideB.length; m2++)
					if (sideB[m2].wallMaterial && WALL_MATERIALS[sideB[m2].wallMaterial]) { matOverride = sideB[m2].wallMaterial; break; }
			var mat = matOverride;
			if (!mat) {
				if (outer)
					mat = 'concrete';
				else {
					var hasBathKit = false, hasBalcony = false;
					sideA.concat(sideB).forEach(function(t) {
						if (t.kind === 'bath' || t.kind === 'kitchen') hasBathKit = true;
						if (t.kind === 'balcony') hasBalcony = true;
					});
					mat = hasBathKit ? 'brick' : (hasBalcony ? 'glass' : 'wood');
				}
			}
			var ids = sideA.concat(sideB).map(function(t) { return t.id; }).sort().join(',');
			var sig = (outer ? 'O' : 'I') + '|' + mat + '|' + ids + '|' + sign + '|' + nx + ',' + ny;
			var last = pending.length ? pending[pending.length - 1] : null;
			if (last && Math.abs(last.hi - lo) < 1e-3 && last.sig === sig) {
				last.hi = hi;
			} else {
				pending.push({ horizontal: horizontal, lineC: lineC, lo: lo, hi: hi, sign: sign,
					nx: nx, ny: ny, outer: outer, mat: mat, sig: sig });
			}
		}
		return pending;
	}
	function emitLine(horizontal, lineC) {
		var list = collectLine(horizontal, lineC);
		for (var j = 0; j < list.length; j++) {
			var g = list[j], len = g.hi - g.lo;
			if (len < 12)
				continue;
			var startC = g.sign > 0 ? g.lo : g.hi;
			var delta = g.sign * len;
			runs.push({
				x0: horizontal ? startC : g.lineC,
				y0: horizontal ? g.lineC : startC,
				dx: horizontal ? delta : 0,
				dy: horizontal ? 0 : delta,
				len: len, horizontal: horizontal,
				nx: g.nx, ny: g.ny, outer: g.outer, mat: g.mat
			});
		}
	}
	var hMap = Object.create(null), vMap = Object.create(null), hVals = [], vVals = [];
	for (var r = 0; r < valid.length; r++) {
		var rm2 = valid[r];
		[ rm2.y, rm2.y + rm2.h ].forEach(function(v) {
			var k = Math.round(v * 1000);
			if (!hMap[k]) { hMap[k] = true; hVals.push(v); }
		});
		[ rm2.x, rm2.x + rm2.w ].forEach(function(v) {
			var k = Math.round(v * 1000);
			if (!vMap[k]) { vMap[k] = true; vVals.push(v); }
		});
	}
	hVals.sort(function(a, b) { return a - b; });
	vVals.sort(function(a, b) { return a - b; });
	for (var hy = 0; hy < hVals.length; hy++)
		emitLine(true, hVals[hy]);
	for (var vx = 0; vx < vVals.length; vx++)
		emitLine(false, vVals[vx]);
	return runs;
}

function buildWallModel(plan) {
	var rooms = (plan && Array.isArray(plan.rooms)) ? plan.rooms : [];
	var keyParts = [];
	for (var i = 0; i < rooms.length; i++)
		keyParts.push(rooms[i].x + ',' + rooms[i].y + ',' + rooms[i].w + ',' + rooms[i].h + ':' +
			(rooms[i].wallMaterial || '') + ':' + (rooms[i].kind || ''));
	var cacheKey = keyParts.join('|') + '#' + (plan ? plan.id : '');
	if (wallModelCache && plan) {
		var hit = wallModelCache.get(plan);
		if (hit && hit.key === cacheKey)
			return hit.model;
	}
	var raw = planarWallRuns(rooms);
	var n = raw.length;
	var x0 = new Float64Array(n), y0 = new Float64Array(n), dx = new Float64Array(n), dy = new Float64Array(n);
	var minX = new Float64Array(n), maxX = new Float64Array(n), minY = new Float64Array(n), maxY = new Float64Array(n);
	var cosNx = new Float64Array(n), cosNy = new Float64Array(n);
	var m24 = new Float64Array(n), m5 = new Float64Array(n);
	var dU0 = new Float64Array(n), dU1 = new Float64Array(n), d24 = new Float64Array(n), d5 = new Float64Array(n);
	var uDoor = new Float64Array(n);
	var hasDoor = new Uint8Array(n), doorMat = new Array(n), material = new Array(n);
	for (var j = 0; j < n; j++) {
		var g = raw[j];
		var mat = (g.mat && WALL_MATERIALS[g.mat]) ? g.mat : (g.outer ? 'concrete' : 'wood');
		material[j] = mat;
		x0[j] = g.x0; y0[j] = g.y0; dx[j] = g.dx; dy[j] = g.dy;
		minX[j] = Math.min(g.x0, g.x0 + g.dx); maxX[j] = Math.max(g.x0, g.x0 + g.dx);
		minY[j] = Math.min(g.y0, g.y0 + g.dy); maxY[j] = Math.max(g.y0, g.y0 + g.dy);
		cosNx[j] = g.nx; cosNy[j] = g.ny;
		m24[j] = materialAttenuationDb(mat, '2.4G');
		m5[j] = materialAttenuationDb(mat, '5G');

		/* Door opening centred on the true shared-boundary overlap (interior
		 * wood door leaf; exterior steel entry door). Interior partitions with
		 * no shared span >= 70 px get no artificial doorway. Door aperture
		 * attenuation is the closed leaf / frame-gap budget, strictly below
		 * the solid wall assembly loss. */
		var dMat, centerU = 0.5, doorPx = Math.min(56, Math.max(34, g.len * 0.36));
		if (g.outer) {
			dMat = 'metal';
			hasDoor[j] = 1;
		} else {
			/* True shared overlap interval along this segment's own direction. */
			var segLo = g.horizontal ? minX[j] : minY[j], segHi = g.horizontal ? maxX[j] : maxY[j];
			var lineC = g.horizontal ? g.y0 : g.x0;
			var refCenter = g.horizontal ? (g.y0 + (g.ny < 0 ? -50 : 50)) : (g.x0 + (g.nx < 0 ? -50 : 50));
			var widestLo = 0, widestHi = 0, widestW = 0;
			for (var ri = 0; ri < rooms.length; ri++) {
				var nb = rooms[ri];
				if (!nb || +nb.w <= 0 || +nb.h <= 0)
					continue;
				var nbCenter = g.horizontal ? (+nb.y + +nb.h / 2) : (+nb.x + +nb.w / 2);
				if (!((refCenter < lineC && nbCenter > lineC) || (refCenter > lineC && nbCenter < lineC)))
					continue;
				var touches = g.horizontal ?
					(Math.abs(+nb.y - lineC) < 1 || Math.abs(+nb.y + +nb.h - lineC) < 1) :
					(Math.abs(+nb.x - lineC) < 1 || Math.abs(+nb.x + +nb.w - lineC) < 1);
				if (!touches)
					continue;
				var lo = g.horizontal ? Math.max(segLo, +nb.x) : Math.max(segLo, +nb.y);
				var hi = g.horizontal ? Math.min(segHi, +nb.x + +nb.w) : Math.min(segHi, +nb.y + +nb.h);
				if (hi - lo > widestW) { widestW = hi - lo; widestLo = lo; widestHi = hi; }
			}
			if (widestW >= 70) {
				dMat = 'wood';
				hasDoor[j] = 1;
				var oCenter = (widestLo + widestHi) / 2;
				centerU = g.horizontal ? (oCenter - g.x0) / g.dx : (oCenter - g.y0) / g.dy;
				doorPx = Math.min(56, Math.max(34, widestW * 0.36));
			} else {
				dMat = 'wood';
				hasDoor[j] = 0;
			}
		}
		if (!hasDoor[j]) {
			dMat = 'wood';
			hasDoor[j] = 0;
		}
		doorMat[j] = dMat;
		centerU = Math.min(1, Math.max(0, centerU));
		uDoor[j] = centerU;
		var du = (doorPx / g.len) / 2;
		dU0[j] = Math.max(0, centerU - du);
		dU1[j] = Math.min(1, centerU + du);
		if (dMat === 'metal') {
			d24[j] = Math.min(materialAttenuationDb('metal', '2.4G') * 0.65, m24[j] * 0.85);
			d5[j] = Math.min(materialAttenuationDb('metal', '5G') * 0.65, m5[j] * 0.85);
		} else {
			d24[j] = Math.min(materialAttenuationDb('wood', '2.4G') * 0.5, m24[j] * 0.6);
			d5[j] = Math.min(materialAttenuationDb('wood', '5G') * 0.5, m5[j] * 0.6);
		}
	}
	var model = { n: n, x0: x0, y0: y0, dx: dx, dy: dy, minX: minX, maxX: maxX, minY: minY, maxY: maxY,
		cosNx: cosNx, cosNy: cosNy, m24: m24, m5: m5, hasDoor: hasDoor, dU0: dU0, dU1: dU1, d24: d24, d5: d5,
		uDoor: uDoor, doorMat: doorMat, material: material };
	if (wallModelCache && plan)
		wallModelCache.set(plan, { key: cacheKey, model: model });
	return model;
}

/* Ray segment (ax,ay)->(bx,by) wall/door loss with bbox rejection and angle correction. */
function rayWallLoss(wallModel, ax, ay, bx, by, band) {
	var is24 = normBandKey(band) === '2.4G';
	var dx = bx - ax, dy = by - ay;
	var rMinX = ax < bx ? ax : bx, rMaxX = ax > bx ? ax : bx;
	var rMinY = ay < by ? ay : by, rMaxY = ay > by ? ay : by;
	var dirLen = Math.sqrt(dx * dx + dy * dy);
	if (dirLen < 1e-9)
		return 0;
	var invDirLen = 1 / dirLen;
	var total = 0;
	var n = wallModel.n, x0 = wallModel.x0, y0 = wallModel.y0, sdx = wallModel.dx, sdy = wallModel.dy;
	var minX = wallModel.minX, maxX = wallModel.maxX, minY = wallModel.minY, maxY = wallModel.maxY;
	var cosNx = wallModel.cosNx, cosNy = wallModel.cosNy;
	var hasDoor = wallModel.hasDoor, dU0 = wallModel.dU0, dU1 = wallModel.dU1;
	var mArr = is24 ? wallModel.m24 : wallModel.m5;
	var dArr = is24 ? wallModel.d24 : wallModel.d5;
	for (var i = 0; i < n; i++) {
		if (maxX[i] < rMinX || minX[i] > rMaxX || maxY[i] < rMinY || minY[i] > rMaxY)
			continue;
		var den = dx * sdy[i] - dy * sdx[i];
		if (den > -1e-6 && den < 1e-6)
			continue;
		var px = x0[i] - ax, py = y0[i] - ay;
		var invDen = 1 / den;
		var tRay = (px * sdy[i] - py * sdx[i]) * invDen;
		if (tRay <= 0.005 || tRay >= 0.995)
			continue;
		var u = (px * dy - py * dx) * invDen;
		if (u <= 0 || u >= 1)
			continue;
		var loss = mArr[i];
		if (hasDoor[i] && u >= dU0[i] && u <= dU1[i])
			loss = dArr[i];
		var cosInc = Math.abs(dx * cosNx[i] + dy * cosNy[i]) * invDirLen;
		if (cosInc > 1)
			cosInc = 1;
		total += loss * (1 + 0.35 * (1 - cosInc));
	}
	return total;
}

function materialPathLoss(dM, band, wallLossDb) {
	var bKey = normBandKey(band);
	var fspl1m = bKey === '2.4G' ? 40.05 : 46.43;
	var d = isFinite(dM) && dM > 0 ? dM : 0.5;
	var loss = fspl1m + 10 * 2.2 * Math.log10(Math.max(0.5, d)) + (Number(wallLossDb) || 0);
	return loss;
}

/* Single unified propagation entry used by BOTH calibration and heat raster
 * so calibrated EIRP and rendered field never diverge. */
function propagationLoss(plan, ax, ay, bx, by, band) {
	var wallModel = buildWallModel(plan);
	var ppm = planPpm(plan);
	var dx = (bx - ax) / ppm, dy = (by - ay) / ppm;
	var dM = Math.sqrt(dx * dx + dy * dy);
	var bKey = normBandKey(band);
	var wLoss = rayWallLoss(wallModel, ax, ay, bx, by, bKey);
	return materialPathLoss(dM, bKey, wLoss);
}

/* Build a fast reusable field evaluator for a floor plan: hoists wall model,
 * ppm and per-source band keys out of the per-pixel loop. */
function createFieldEvaluator(plan, sources, opts) {
	var wallModel = buildWallModel(plan);
	var ppm = planPpm(plan), invPpm = 1 / ppm;
	var list = Array.isArray(sources) ? sources : [];
	var nSrc = list.length;
	var sx = new Float64Array(nSrc), sy = new Float64Array(nSrc), dz2 = new Float64Array(nSrc), pwr = new Float64Array(nSrc), is24 = new Uint8Array(nSrc);
	for (var i = 0; i < nSrc; i++) {
		sx[i] = Number(list[i].x) || 0;
		sy[i] = Number(list[i].y) || 0;
		var dzv = Number(list[i].dzM) || 0;
		dz2[i] = dzv * dzv;
		pwr[i] = Number(list[i].power) || 0;
		var b = list[i].band || (opts && opts.band) || ((list[i].bands && list[i].bands.indexOf('5G') < 0 && list[i].bands.indexOf('2.4G') >= 0) ? '2.4G' : '5G');
		is24[i] = normBandKey(b) === '2.4G' ? 1 : 0;
	}

	/* Split axis-aligned segments into compact horizontal / vertical tables.
	 * For an axis-aligned wall the intersection parameter collapses to
	 * t = (wallCoord - aCoord) / rayDelta and cosInc = |rayDeltaOther| / len,
	 * so neither denominator division nor normal dot product is needed per wall. */
	var nSeg = wallModel.n, x0 = wallModel.x0, y0 = wallModel.y0;
	var dxA = wallModel.dx, dyA = wallModel.dy;
	var minX = wallModel.minX, maxX = wallModel.maxX, minY = wallModel.minY, maxY = wallModel.maxY;
	var hasDoor = wallModel.hasDoor, dU0 = wallModel.dU0, dU1 = wallModel.dU1;
	var m24 = wallModel.m24, m5 = wallModel.m5, d24 = wallModel.d24, d5 = wallModel.d5;
	var hIdx = [], vIdx = [];
	for (var s = 0; s < nSeg; s++) {
		if (Math.abs(dyA[s]) < 1e-9)
			hIdx.push(s);
		else if (Math.abs(dxA[s]) < 1e-9)
			vIdx.push(s);
	}
	var nH = hIdx.length, nV = vIdx.length;
	var hY = new Float64Array(nH), hMinX = new Float64Array(nH), hMaxX = new Float64Array(nH);
	var hDoorLo = new Float64Array(nH), hDoorHi = new Float64Array(nH);
	var hM24 = new Float64Array(nH), hD24 = new Float64Array(nH), hM5 = new Float64Array(nH), hD5 = new Float64Array(nH);
	for (var hi = 0; hi < nH; hi++) {
		var si = hIdx[hi];
		hY[hi] = y0[si]; hMinX[hi] = minX[si]; hMaxX[hi] = maxX[si];
		var hxA = x0[si] + dU0[si] * dxA[si], hxB = x0[si] + dU1[si] * dxA[si];
		hDoorLo[hi] = hasDoor[si] ? Math.min(hxA, hxB) : Infinity;
		hDoorHi[hi] = hasDoor[si] ? Math.max(hxA, hxB) : -Infinity;
		hM24[hi] = m24[si]; hD24[hi] = d24[si]; hM5[hi] = m5[si]; hD5[hi] = d5[si];
	}
	var vX = new Float64Array(nV), vMinY = new Float64Array(nV), vMaxY = new Float64Array(nV);
	var vDoorLo = new Float64Array(nV), vDoorHi = new Float64Array(nV);
	var vM24 = new Float64Array(nV), vD24 = new Float64Array(nV), vM5 = new Float64Array(nV), vD5 = new Float64Array(nV);
	for (var vi = 0; vi < nV; vi++) {
		var sj = vIdx[vi];
		vX[vi] = x0[sj]; vMinY[vi] = minY[sj]; vMaxY[vi] = maxY[sj];
		var vyA = y0[sj] + dU0[sj] * dyA[sj], vyB = y0[sj] + dU1[sj] * dyA[sj];
		vDoorLo[vi] = hasDoor[sj] ? Math.min(vyA, vyB) : Infinity;
		vDoorHi[vi] = hasDoor[sj] ? Math.max(vyA, vyB) : -Infinity;
		vM24[vi] = m24[sj]; vD24[vi] = d24[sj]; vM5[vi] = m5[sj]; vD5[vi] = d5[sj];
	}

	function bestRssiAt(x, y) {
		var best = -120;
		for (var i = 0; i < nSrc; i++) {
			var ax = sx[i], ay = sy[i];
			var dx = x - ax, dy = y - ay;
			var distPx = Math.sqrt(dx * dx + dy * dy);
			/* 3D straight-line distance including inter-floor height difference */
			var dHorizM = distPx * invPpm;
			var dM = dz2[i] > 0 ? Math.sqrt(dHorizM * dHorizM + dz2[i]) : dHorizM;
			if (dM < 0.5)
				dM = 0.5;
			var use24 = is24[i] === 1;
			var baseLoss = (use24 ? 40.05 : 46.43) + 10 * 2.2 * Math.log10(dM);
			/* Exact branch-and-bound: walls only add non-negative loss, so a
			 * source whose free-space RSSI already loses to `best` can skip
			 * ray tracing altogether. */
			if (pwr[i] - baseLoss <= best)
				continue;
			var wallLoss = 0;
			if (distPx > 1e-9) {
				if (dy !== 0) {
					var invDy = 1 / dy;
					var cosIncH = Math.abs(dy) / distPx;
					if (cosIncH > 1) cosIncH = 1;
					var angH = 1 + 0.35 * (1 - cosIncH);
					var mH = use24 ? hM24 : hM5, dH = use24 ? hD24 : hD5;
					for (var h = 0; h < nH; h++) {
						var th = (hY[h] - ay) * invDy;
						if (th <= 0.005 || th >= 0.995)
							continue;
						var hx = ax + dx * th;
						if (hx <= hMinX[h] || hx >= hMaxX[h])
							continue;
						wallLoss += ((hx >= hDoorLo[h] && hx <= hDoorHi[h]) ? dH[h] : mH[h]) * angH;
					}
				}
				if (dx !== 0) {
					var invDx = 1 / dx;
					var cosIncV = Math.abs(dx) / distPx;
					if (cosIncV > 1) cosIncV = 1;
					var angV = 1 + 0.35 * (1 - cosIncV);
					var mV = use24 ? vM24 : vM5, dV = use24 ? vD24 : vD5;
					for (var v = 0; v < nV; v++) {
						var tv = (vX[v] - ax) * invDx;
						if (tv <= 0.005 || tv >= 0.995)
							continue;
						var hy = ay + dy * tv;
						if (hy <= vMinY[v] || hy >= vMaxY[v])
							continue;
						wallLoss += ((hy >= vDoorLo[v] && hy <= vDoorHi[v]) ? dV[v] : mV[v]) * angV;
					}
				}
			}
			var rssi = pwr[i] - (baseLoss + wallLoss);
			if (rssi > best)
				best = rssi;
		}
		return best;
	}
	return { bestRssiAt: bestRssiAt, wallModel: wallModel };
}

function collectTelemetry(nodes, placements, plan) {
	var list = Array.isArray(nodes) ? nodes : [];
	var sources = [];
	var links = [];
	var stats = {
		assocIeNodes: 0, signalIeNodes: 0, powerFallbackNodes: 0,
		assocSamples: 0, meshSamples: 0, rejectedRecords: 0,
		malformedBlobs: 0, totalClients: 0, totalLinks: 0,
		limitsHit: 0, ieBytes: 0
	};
	var ppm = planPpm(plan);
	/* A station dump is attached to the measured child, even when the radio
	 * MAC differs from its AL MAC. Locate endpoints by topology identity. */
	var nodeKeys = Object.create(null);
	var keys = list.map(function(n, i) {
		if (!n)
			return null;
		var key = String(n.__topoNodeKey || n.node_id || n.al_mac || n.br_mac || n.hostname || ('n' + i)).slice(0, 96);
		nodeKeys[key] = (n.online === false || n.blocked || n.need_re_pair || n.need_admit) ? null : key;
		if (n.node_id)
			nodeKeys[n.node_id] = nodeKeys[key];
		return nodeKeys[key];
	});
	function account(rep, bytes) {
		stats.ieBytes += bytes;
		if (!rep.ok)
			stats.malformedBlobs++;
		stats.rejectedRecords += rep.rejected.length;
	}

	for (var idx = 0; idx < list.length; idx++) {
		var n = list[idx];
		var key = keys[idx];
		if (!key)
			continue;
		if (stats.ieBytes >= MAX_TELEMETRY_BYTES) {
			stats.limitsHit++;
			break;
		}
		var fallbackPower = nodePower(n);
		/* Some proprietary/closed wireless platforms do not export txpower via
		 * radios[]. Use a transparent standard 20 dBm estimate for online router
		 * nodes (flagged estimatedPower) instead of dropping coverage entirely. */
		var powerEstimated = false;
		if (fallbackPower === null && (n.online !== false) && !n.blocked && (n.radio_online !== false)) {
			fallbackPower = DEFAULT_POWER_ESTIMATE_DBM;
			powerEstimated = true;
		}
		var pos = pointOf(placements, key);
		var noiseFloor = num(n.noise_floor_dbm);
		if (noiseFloor === null || noiseFloor < NOISE_MIN || noiseFloor > NOISE_MAX)
			noiseFloor = NOISE_DEFAULT;

		var report = parseIeBlob(n.ies);
		account(report, blobByteLength(n.ies));

		/* Index decoded IEs by MAC so per-client / per-link telemetry binds to
		 * the correct entity instead of being averaged blindly.  Null-prototype
		 * maps prevent inherited keys from ever matching a MAC or node key. */
		var assocByMac = Object.create(null), meshByMac = Object.create(null);
		report.assoc.forEach(function(r) { assocByMac[lc(r.mac)] = r; });
		report.mesh.forEach(function(r) { meshByMac[lc(r.mac)] = r; });

		var assocSamples = [];
		var clients = Array.isArray(n.clients) ? n.clients : [];
		for (var ci = 0; ci < clients.length; ci++) {
			var c = clients[ci];
			if (!c || c.blocked === true || c.conn_type === 'wired' || c.conn_type === 'lan')
				continue;
			if (stats.totalClients >= MAX_TELEMETRY_CLIENTS ||
			    stats.ieBytes >= MAX_TELEMETRY_BYTES) {
				stats.limitsHit++;
				break;
			}
			stats.totalClients++;
			var addr = String(c.mac || c.client_mac || '').toLowerCase();
			var cmac = lc(addr);
			var cpos = (num(c.x) !== null && num(c.y) !== null) ? { x: +c.x, y: +c.y } : null;
			if (!cpos && cmac)
				cpos = pointOf(placements, 'c:' + key + ':' + addr) ||
					pointOf(placements, 'c:' + addr) || pointOf(placements, 'c:' + cmac);
			/* Only the first Associated Stations record of a client-specific
			 * IE can describe that client; validate TLV framing in full but
			 * skip decoding the remaining records. */
			var cRep = parseIeBlob(c.ies, { assocLimit: 1, meshLimit: 0 });
			if (c.ies !== undefined && c.ies !== null && c.ies !== '')
				account(cRep, blobByteLength(c.ies));
			var cSingle = cRep.assoc[0] || null;
			if (cSingle && cmac && lc(cSingle.mac) !== cmac)
				cSingle = null;
			var cRec = (cmac && hasOwn(assocByMac, cmac) && assocByMac[cmac]) || cSingle;
			var v = cRec ? validateSnrRecord(cRec) : { ok: false };
			if (v.ok && pos && cpos) {
				var dM = distanceM(plan, pos, cpos, ppm);
				var loss = propagationLoss(plan, pos.x, pos.y, cpos.x, cpos.y, n.band || '5G');
				assocSamples.push({ snr: v.snr, noise: v.noise, loss: loss, measured: false });
				stats.assocSamples++;
			}
			/* Direct SNR field (decoded IE or standard nl80211 measurement) is also accepted. */
			var cSnr = (c.assoc_ie_snr !== undefined && c.assoc_ie_snr !== null) ? c.assoc_ie_snr : c.assoc_snr;
			var direct = validateSnrRecord({ snr: cSnr, rssi: c.signal, noise: c.noise_dbm }, true);
			if (direct.ok && pos && cpos && !(v.ok)) {
				assocSamples.push({
					snr: direct.snr, noise: direct.noise, measured: true,
					loss: propagationLoss(plan, pos.x, pos.y, cpos.x, cpos.y, n.band || '5G')
				});
				stats.assocSamples++;
			}
		}

		var meshSamples = [];
		var meshLinks = Array.isArray(n.mesh_links) ? n.mesh_links : [];
		for (var li = 0; li < meshLinks.length; li++) {
			var l = meshLinks[li];
			if (!l || l.disabled)
				continue;
			if (stats.totalLinks >= MAX_TELEMETRY_LINKS ||
			    stats.ieBytes >= MAX_TELEMETRY_BYTES) {
				stats.limitsHit++;
				break;
			}
			stats.totalLinks++;
			var peer = String(l.peer_mac || l.mac || '').toLowerCase();
			var pmac = lc(peer);
			/* Keep the station MAC for IE matching. For a first-hop sample
			 * from rpcd it identifies this AP, not the far end of the line. */
			var parent = n.backhaul_type === '80211s' && +n.hops === 1 && n.parent_node_id;
			var target = l.peer_key || l.peer_node_id || parent || peer;
			var toKey = hasOwn(nodeKeys, target) ? nodeKeys[target] : target;
			if (toKey === null || toKey === key)
				continue;
			var ppos = (num(l.x) !== null && num(l.y) !== null) ? { x: +l.x, y: +l.y } : null;
			if (!ppos)
				ppos = pointOf(placements, toKey) || (target === peer && pointOf(placements, pmac));
			if (!pos || !ppos)
				continue;
			var mRep = parseIeBlob(l.ies, { assocLimit: 0, meshLimit: 1 });
			if (l.ies !== undefined && l.ies !== null && l.ies !== '')
				account(mRep, blobByteLength(l.ies));
			var mSingle = mRep.mesh[0] || null;
			if (mSingle && pmac && lc(mSingle.mac) !== pmac)
				mSingle = null;
			var mRec = (pmac && hasOwn(meshByMac, pmac) && meshByMac[pmac]) || mSingle;
			var mv = mRec ? validateSnrRecord(mRec) : { ok: false };
			var mSnr = (l.signal_strength_ie_snr !== undefined && l.signal_strength_ie_snr !== null) ?
				l.signal_strength_ie_snr : l.mesh_snr;
			var directMesh = validateSnrRecord({ snr: mSnr, rssi: l.link_rssi_dbm, noise: l.noise_dbm }, true);
			var chosen = mv.ok ? mv : (directMesh.ok ? directMesh : null);
			var dM = distanceM(plan, pos, ppos, ppm);
			var loss = pathLoss(dM, !!roomPenalty(plan, pos, ppos));
			if (chosen) {
				meshSamples.push({ snr: chosen.snr, noise: chosen.noise, loss: loss, measured: !mv.ok });
				stats.meshSamples++;
			}
			/* Mesh link priority: Signal Strength IE SNR -> nl80211 measured SNR -> transmit power. */
			links.push({
				key: key + '>' + pmac,
				linkId: l.link_id || '',
				from: key, to: pmac, toKey: toKey,
				snr: chosen ? chosen.snr : null,
				source: chosen ? (mv.ok ? SOURCE_SIGNAL : SOURCE_NL80211) : SOURCE_POWER,
				noise: chosen ? chosen.noise : noiseFloor,
				loss: loss,
				fallbackPower: fallbackPower,
				rejected: !chosen
			});
		}

		var assocCal = calibratePower(assocSamples, fallbackPower);
		var meshCal = calibratePower(meshSamples, fallbackPower);
		/* Coverage heat map (client-perceived RF) prioritizes Associated
		 * Stations IE SNR; Mesh Signal Strength IE is the secondary channel. */
		var assocIeCount = 0, meshIeCount = 0;
		for (var ai = 0; ai < assocSamples.length; ai++)
			if (!assocSamples[ai].measured)
				assocIeCount++;
		for (var mi = 0; mi < meshSamples.length; mi++)
			if (!meshSamples[mi].measured)
				meshIeCount++;
		var chosenCal = (assocSamples.length) ? {
			power: assocCal.power,
			source: assocIeCount ? SOURCE_ASSOC : SOURCE_NL80211,
			samples: assocSamples.length
		} : (meshSamples.length) ? {
			power: meshCal.power,
			source: meshIeCount ? SOURCE_SIGNAL : SOURCE_NL80211,
			samples: meshSamples.length
		} : {
			power: fallbackPower, source: SOURCE_POWER, samples: 0
		};
		var cfLoss = isFinite(Number(n.slab_loss_db)) ? Math.max(0, Number(n.slab_loss_db)) : crossFloorLossDb(n.floor_delta, n.slab_material);
		if (cfLoss > 0) {
			/* Cross-floor AP: radiated power attenuated by slab loss reaches this floor. */
			var cfPower = fallbackPower !== null ? Math.max(0, Math.round((fallbackPower - cfLoss) * 10) / 10) : null;
			if (cfPower !== null && pos && isFinite(pos.x) && isFinite(pos.y)) {
				sources.push({
					key: key,
					name: String(n.alias || n.hostname || n.node_id || '').slice(0, 48),
					power: cfPower,
					fallbackPower: fallbackPower,
					powerEstimated: powerEstimated,
					source: SOURCE_CROSS_FLOOR,
					slabLossDb: cfLoss,
					dzM: Number(n.dz_m) || 0,
					snrSamples: 0,
					meshPower: null,
					meshSource: SOURCE_CROSS_FLOOR,
					bands: '',
					x: pos.x,
					y: pos.y
				});
			}
			continue;
		}
		if (assocSamples.length) stats.assocIeNodes++;
		else if (meshSamples.length) stats.signalIeNodes++;
		else stats.powerFallbackNodes++;

		if (chosenCal.power === null || !pos || !isFinite(pos.x) || !isFinite(pos.y))
			continue;
		sources.push({
			key: key,
			name: String(n.alias || n.hostname || n.node_id || '').slice(0, 48),
			power: chosenCal.power,
			fallbackPower: fallbackPower,
			powerEstimated: powerEstimated,
			dzM: 0,
			source: chosenCal.source,
			snrSamples: chosenCal.samples,
			meshPower: meshCal.power,
			meshSource: meshSamples.length ? (meshIeCount ? SOURCE_SIGNAL : SOURCE_NL80211) : SOURCE_POWER,
			bands: (Array.isArray(n.radios) ? n.radios.map(function(r) { return String(r.band || ''); }) : []).filter(Boolean).sort().join(','),
			x: pos.x,
			y: pos.y
		});
	}
	return { sources: sources, links: links, stats: stats };
}

function snrGrade(snr) {
	if (snr === null || snr === undefined)
		return { key: 'unknown', labelKey: 'Unknown', label: t('Unknown'), color: '#64748b' };
	if (snr >= 35)
		return { key: 'excellent', labelKey: 'Excellent', label: t('Excellent'), color: '#dc2626' };
	if (snr >= 20)
		return { key: 'good', labelKey: 'Good', label: t('Good'), color: '#ea580c' };
	return { key: 'poor', labelKey: 'Poor', label: t('Poor'), color: '#0d9488' };
}

var api = {
	EID_VENDOR: EID_VENDOR,
	OUI: OUI,
	TYPE_ASSOC: TYPE_ASSOC,
	TYPE_SIGNAL: TYPE_SIGNAL,
	SOURCE_ASSOC: SOURCE_ASSOC,
	SOURCE_SIGNAL: SOURCE_SIGNAL,
	SOURCE_NL80211: SOURCE_NL80211,
	SOURCE_POWER: SOURCE_POWER,
	SOURCE_CROSS_FLOOR: SOURCE_CROSS_FLOOR,
	slabAttenuationDb: slabAttenuationDb,
	propagationLoss: propagationLoss,
	createFieldEvaluator: createFieldEvaluator,
	WALL_MATERIALS: WALL_MATERIALS,
	materialAttenuationDb: materialAttenuationDb,
	buildWallModel: buildWallModel,
	rayWallLoss: rayWallLoss,
	materialPathLoss: materialPathLoss,
	crossFloorLossDb: crossFloorLossDb,
	NOISE_DEFAULT: NOISE_DEFAULT,
	hexToBytes: hexToBytes,
	bytesToHex: bytesToHex,
	parseIeBlob: parseIeBlob,
	validateSnrRecord: validateSnrRecord,
	collectTelemetry: collectTelemetry,
	calibratePower: calibratePower,
	pathLoss: pathLoss,
	planPpm: planPpm,
	radioPowerDb: radioPowerDb,
	snrGrade: snrGrade
};

if (typeof module !== 'undefined' && module.exports)
	module.exports = api;
if (typeof baseclass !== 'undefined')
	return baseclass.extend(api);
