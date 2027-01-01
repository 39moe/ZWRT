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
				var loss = pathLoss(dM, !!roomPenalty(plan, pos, cpos));
				assocSamples.push({ snr: v.snr, noise: v.noise, loss: loss, measured: false });
				stats.assocSamples++;
			}
			/* Direct SNR field (decoded IE or standard nl80211 measurement) is also accepted. */
			var cSnr = (c.assoc_ie_snr !== undefined && c.assoc_ie_snr !== null) ? c.assoc_ie_snr : c.assoc_snr;
			var direct = validateSnrRecord({ snr: cSnr, rssi: c.signal, noise: c.noise_dbm }, true);
			if (direct.ok && pos && cpos && !(v.ok)) {
				assocSamples.push({
					snr: direct.snr, noise: direct.noise, measured: true,
					loss: pathLoss(distanceM(plan, pos, cpos, ppm), !!roomPenalty(plan, pos, cpos))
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
