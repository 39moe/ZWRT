'use strict';
/*
 * Deterministic 802.11s Mesh + dense client simulation for ZMesh PR #669.
 * Reproduces a single-router deployment (no physical Mesh sub-router available)
 * with 6 logical Mesh radios, 8 Mesh links and 180 associated clients, plus
 * realistic noise-floor heterogeneity, tx-power reporting drift, and every
 * Associated Stations IE / Signal Strength IE failure mode.
 */
const path = require('path');
const { loadModule } = require('./load_luci');

const SRC = path.join(__dirname, '..', 'htdocs/luci-static/resources/zmesh');
const OUT = path.join(__dirname, 'data.json');
const floorplan = loadModule(path.join(SRC, 'floorplan.js'));
const signal_ie = loadModule(path.join(SRC, 'signal_ie.js'));

const plan = floorplan.getTemplate('fourbed');
const ppm = signal_ie.planPpm(plan);

function rng(seed) {
	let s = seed >>> 0;
	return () => {
		s = (Math.imul(s, 1664525) + 1013904223) >>> 0;
		return s / 4294967296;
	};
}
const rand = rng(0x5a4d4853);

function i8(v) { return (Math.round(v) < 0 ? Math.round(v) + 256 : Math.round(v)) & 0xff; }
function macOf(prefix, n) {
	return prefix + ':' + [0, 1, 2].map((k) => {
		const b = (n >> (k * 8)) & 0xff;
		return (b < 16 ? '0' : '') + b.toString(16);
	}).join(':');
}
function macBytes(mac) {
	return mac.split(':').map((x) => parseInt(x, 16));
}
function tlv(eid, body) {
	if (body.length > 255) throw new Error('IE body exceeds 255 octets');
	return [eid, body.length].concat(body);
}
/* IEEE 802.11 IE Length is one octet: chunk records into <=255-octet IEs. */
function vendorIe(type, records, recLen) {
	const maxRec = Math.floor((255 - 6) / recLen);
	const out = [];
	for (let start = 0; start < records.length; start += maxRec) {
		const chunk = records.slice(start, start + maxRec);
		const body = [0x02, 0x5a, 0x4d, type, 0x01, chunk.length];
		chunk.forEach((r) => {
			body.push(...macBytes(r.mac));
			body.push(i8(r.rssi), i8(r.noise), r.snr & 0xff, r.flags || 0);
		if (recLen === 11)
			body.push(i8(r.txpower));
		});
		out.push(...tlv(221, body));
	}
	return out;
}
function bytesToHex(bytes) {
	return bytes.map((b) => ((b & 0xff) < 16 ? '0' : '') + (b & 0xff).toString(16)).join('');
}
function ieBlob(assocRecords, signalRecords, corruptKind) {
	const bytes = [];
	/* Realistic unrelated IEs that a strict TLV walker must skip. */
	bytes.push(...tlv(0, [0x5a, 0x4d, 0x65, 0x73, 0x68]));
	bytes.push(...tlv(48, [0x01, 0x00, 0x00, 0x00, 0x00]));
	if (corruptKind === 'truncated') {
		if (assocRecords.length) {
			const good = vendorIe(0x41, assocRecords.slice(0, Math.max(0, assocRecords.length - 1)), 10);
			bytes.push(...good);
		}
		/* Trailing TLV whose Length exceeds the remaining buffer. */
		bytes.push(221, 40, 0x02, 0x5a, 0x4d, 0x41, 0x01, 0x02);
		return bytesToHex(bytes);
	}
	if (assocRecords.length)
		bytes.push(...vendorIe(0x41, assocRecords, 10));
	if (signalRecords && signalRecords.length)
		bytes.push(...vendorIe(0x42, signalRecords, 11));
	if (corruptKind === 'bad_oui') {
		bytes.push(...tlv(221, [ 0xaa, 0xbb, 0xcc, 0x41, 0x01, 0x00 ]));
	} else if (corruptKind === 'count_mismatch') {
		bytes.push(...tlv(221, [ 0x02, 0x5a, 0x4d, 0x41, 0x01, 0x05 ]));
	}
	return bytesToHex(bytes);
}

function buildFixture() {
/* 6 simulated Mesh radios placed in distinct rooms. */
const NODES = [
	{ id: 'R0', key: 'n:mesh-r0', role: 'controller', alias: 'Living AP',       x: 490, y: 170, txpower: 20, drift:  2.0, noise: -88 },
	{ id: 'R1', key: 'n:mesh-r1', role: 'agent',      alias: 'Master AP',       x: 165, y: 170, txpower: 17, drift: -3.5, noise: -96 },
	{ id: 'R2', key: 'n:mesh-r2', role: 'agent',      alias: 'Guest AP',        x: 825, y: 170, txpower: 20, drift:  4.5, noise: -91 },
	{ id: 'R3', key: 'n:mesh-r3', role: 'agent',      alias: 'Dining AP',       x: 380, y: 395, txpower: 15, drift: -1.5, noise: -94 },
	{ id: 'R4', key: 'n:mesh-r4', role: 'agent',      alias: 'Balcony AP',      x: 815, y: 560, txpower: 18, drift:  3.0, noise: -98 },
	{ id: 'R5', key: 'n:mesh-r5', role: 'agent',      alias: 'Kids AP',         x: 165, y: 560, txpower: 16, drift: -4.0, noise: -90 }
];

const LINKS = [
	[ 'R0', 'R1' ], [ 'R0', 'R2' ], [ 'R0', 'R3' ], [ 'R3', 'R5' ],
	[ 'R3', 'R4' ], [ 'R2', 'R4' ], [ 'R1', 'R5' ], [ 'R1', 'R3' ]
];

function roomOf(x, y) {
	return plan.rooms.find((r) => x >= r.x && x <= r.x + r.w && y >= r.y && y <= r.y + r.h) || null;
}
function wallPenalty(a, b) {
	const ra = roomOf(a.x, a.y), rb = roomOf(b.x, b.y);
	return (ra && rb && ra.id !== rb.id) ? 1 : 0;
}
function trueRssi(node, pt) {
	const dM = Math.sqrt(((pt.x - node.x) / ppm) ** 2 + ((pt.y - node.y) / ppm) ** 2);
	return (node.txpower + node.drift) - signal_ie.propagationLoss(plan, node.x, node.y, pt.x, pt.y, '5G');
}
function bestTrueRssi(pt) {
	let best = -120, bestNode = null;
	NODES.forEach((n) => {
		const v = trueRssi(n, pt);
		if (v > best) { best = v; bestNode = n; }
	});
	return { rssi: best, node: bestNode };
}

const placements = {};
NODES.forEach((n) => { placements[n.key] = { x: n.x, y: n.y }; });

/* Generate 180 associated clients (30 per node) across rooms. */
const CLIENTS_PER_NODE = 30;
let clientSeq = 0;
const categories = {
	valid: 0, missing: 0, truncated: 0, bad_oui: 0, count_mismatch: 0,
	snr_out_of_range: 0, inconsistent: 0, high_noise: 0
};
const clientTruth = [];

const nodes = NODES.map((n, ni) => {
	const clients = [];
	const assocRecords = [];
	for (let i = 0; i < CLIENTS_PER_NODE; i++) {
		const mac = macOf('a4:2b:8c', ++clientSeq);
		/* Scatter clients near their serving AP, inside the floor plan. */
		const ang = rand() * Math.PI * 2;
		const rad = 40 + rand() * 195;
		let x = Math.max(55, Math.min(945, Math.round(n.x + Math.cos(ang) * rad)));
		let y = Math.max(55, Math.min(625, Math.round(n.y + Math.sin(ang) * rad)));
		const rm = roomOf(x, y);
		if (!rm) {
			x = n.x; y = n.y;
		}
		const pt = { x, y };
		const shadowing = (rand() - 0.5) * 2.4;
		const rssi = Math.round((trueRssi(n, pt) + shadowing) * 10) / 10;
		const noise = n.noise;
		const snr = Math.max(0, Math.round(rssi - noise));
		const roll = rand();
		let cat = 'valid';
		if (roll < 0.62) cat = 'valid';
		else if (roll < 0.74) cat = 'missing';
		else if (roll < 0.80) cat = 'truncated';
		else if (roll < 0.85) cat = 'bad_oui';
		else if (roll < 0.90) cat = 'count_mismatch';
		else if (roll < 0.95) cat = 'snr_out_of_range';
		else if (roll < 0.98) cat = 'inconsistent';
		else cat = 'high_noise';
		categories[cat]++;

		let rec = null;
		if (cat === 'valid' || cat === 'high_noise' || cat === 'snr_out_of_range' || cat === 'inconsistent') {
			let rssiF = rssi, noiseF = noise, snrF = snr;
			if (cat === 'high_noise') {
				noiseF = -83; /* transient interference +8 dB */
				snrF = Math.round(rssi - noiseF);
			} else if (cat === 'snr_out_of_range') {
				snrF = 255;
			} else if (cat === 'inconsistent') {
				snrF = Math.min(90, snr + 18);
			}
			rec = { mac, rssi: rssiF, noise: noiseF, snr: snrF, flags: 0x01 };
			if (cat !== 'truncated')
				assocRecords.push(rec);
		}
		clients.push({
			mac, x, y, signal: rssi, noise_dbm: noise,
			_category: cat
		});
		placements['c:' + mac] = { x, y };
		clientTruth.push({
			mac, node: n.id, x, y, category: cat,
			trueRssi: rssi, trueSnr: snr, noise: noise
		});
	}

	/* Per-node IE blob: valid Associated Stations IE plus simulated corruption
	 * at the node level, so the TLV walker is exercised on realistic payloads. */
	let ies;
	if (ni === 1) ies = ieBlob(assocRecords, [], 'truncated');
	else if (ni === 3) ies = ieBlob(assocRecords, [], 'bad_oui');
	else if (ni === 5) ies = ieBlob(assocRecords, [], 'count_mismatch');
	else ies = ieBlob(assocRecords, []);

	return {
		__topoNodeKey: n.key,
		node_id: n.id,
		alias: n.alias,
		role: n.role,
		online: true,
		noise_floor_dbm: n.noise,
		radios: [ { band: '5G', txpower: n.txpower, disabled: false } ],
		ies,
		clients,
		mesh_links: []
	};
});

/* 8 Mesh links with Signal Strength IE SNR (6 valid, 2 corrupted). */
const nodeById = {};
const specById = {};
nodes.forEach((n) => { nodeById[n.node_id] = n; });
NODES.forEach((n) => { specById[n.id] = n; });
const linkTruth = [];
LINKS.forEach((pair, li) => {
	const a = specById[pair[0]], b = specById[pair[1]];
	const dM = Math.sqrt(((a.x - b.x) / ppm) ** 2 + ((a.y - b.y) / ppm) ** 2);
	const wall = !!wallPenalty(a, b);
	const rssi = Math.round(((a.txpower + a.drift) - signal_ie.pathLoss(dM, wall)) * 10) / 10;
	const noise = a.noise;
	const snr = Math.max(0, Math.round(rssi - noise));
	const cat = (li === 2) ? 'truncated' : (li === 6) ? 'missing' : 'valid';
	const peerMac = macOf('02:5a:4d', li + 1);
	if (cat === 'valid') {
		const rec = { mac: peerMac, rssi, noise, snr, txpower: a.txpower, flags: 0x02 };
		const blob = ieBlob([], [rec], 'none');
		nodeById[pair[0]].mesh_links.push({
			link_id: 'L' + li, peer_mac: peerMac, peer_key: b.key, x: b.x, y: b.y,
			link_rssi_dbm: rssi, noise_dbm: noise, ies: blob, _category: cat
		});
	} else {
		nodeById[pair[0]].mesh_links.push({
			link_id: 'L' + li, peer_mac: peerMac, peer_key: b.key, x: b.x, y: b.y,
			link_rssi_dbm: rssi, noise_dbm: noise,
			ies: cat === 'truncated' ? ieBlob([], [], 'truncated') : '',
			_category: cat
		});
	}
	linkTruth.push({
		link_id: 'L' + li,
		key: nodeById[pair[0]].__topoNodeKey + '>' + peerMac,
		from: a.id, to: b.id, category: cat,
		trueRssi: rssi, trueSnr: snr, noise: noise,
		distanceM: Math.round(dM * 100) / 100, wall: wall
	});
});

/* Ground truth at 3 sample points per room (33 points). */
const roomTruth = [];
plan.rooms.forEach((rm) => {
	[[0.32, 0.40], [0.50, 0.50], [0.68, 0.60]].forEach(([fx, fy], k) => {
		const pt = { x: rm.x + rm.w * fx, y: rm.y + rm.h * fy };
		const best = bestTrueRssi(pt);
		roomTruth.push({
			room: rm.id, sample: k, x: pt.x, y: pt.y,
			trueRssi: Math.round(best.rssi * 100) / 100,
			trueSnr: Math.round((best.rssi - best.node.noise) * 100) / 100,
			node: best.node.id
		});
	});
});

function grade(rssi) {
	return rssi >= -50 ? 'excellent' : rssi >= -65 ? 'good' : 'poor';
}
roomTruth.forEach((r) => { r.grade = grade(r.trueRssi); });
clientTruth.forEach((c) => { c.grade = grade(c.trueRssi); });

return {
	seed: 0x5a4d4853,
	planId: plan.id,
	ppm,
	placements,
	nodes,
	roomTruth,
	clientTruth,
	linkTruth,
	categories,
	nodeSpec: NODES
};
}

module.exports = { buildFixture };
