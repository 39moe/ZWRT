// SPDX-License-Identifier: GPL-2.0-only
'use strict';
'require view';
'require dom';
'require poll';
'require ui';
'require zmesh.api as api';
'require zmesh.floorplan as floorplan';

var covToggleSeq = 0;
var mergeRenderGen = 0;
var mergeCovBatchGen = 0;
var mergeProjGen = 0;

function buildMaterialSection() {
	var mats = [
		{ key: 'glass', name: _('Glass window (4-6 mm)') },
		{ key: 'wood', name: _('Timber door / gypsum board') },
		{ key: 'brick', name: _('Brick / block masonry wall') },
		{ key: 'lowe', name: _('Low-E double glazing') },
		{ key: 'concrete', name: _('Reinforced concrete shear wall') },
		{ key: 'metal', name: _('Steel security door') }
	];
	var val = { glass: [ 2.5, 4 ], wood: [ 3, 5 ], brick: [ 7, 10 ], lowe: [ 10, 14 ], concrete: [ 17, 25 ], metal: [ 22, 28 ] };
	var cards = mats.map(function(m) {
		var v = val[m.key];
		var levelCls = v[1] < 6 ? 'l-low' : (v[1] < 16 ? 'l-mid' : 'l-high');
		var levelTxt = v[1] < 6 ? _('Low loss') : (v[1] < 16 ? _('Moderate loss') : _('High loss'));
		return E('div', { 'class': 'zmesh-fp-mat-card' }, [
			E('div', { 'class': 'zmesh-fp-mat-name' }, [ m.name ]),
			E('div', { 'class': 'zmesh-fp-mat-chips' }, [
				E('span', { 'class': 'zmesh-fp-mat-badge' }, [ '2.4G ' + v[0] + ' dB' ]),
				E('span', { 'class': 'zmesh-fp-mat-badge' }, [ '5G ' + v[1] + ' dB' ]),
				E('span', { 'class': 'zmesh-fp-mat-level ' + levelCls }, [ levelTxt ])
			])
		]);
	});
	var grid = E('div', { 'class': 'zmesh-fp-mat-grid' });
	cards.forEach(function(c) { grid.appendChild(c); });
	return E('div', { 'class': 'zmesh-fp-atten-card' }, [
		E('strong', {}, [ _('Household wall & door attenuation reference (2.4 GHz / 5 GHz)') ]),
		grid
	]);
}

function slabLabel(key, atten) {
	var names = {
		concrete: _('Concrete slab'),
		wood: _('Timber slab'),
		open: _('Open void (no slab)')
	};
	return (names[key] || key) + ' · ' + atten + ' dB';
}

/* Wall material option labels reuse the attenuation reference msgids so the
 * same translation serves both surfaces. Keys mirror the floorplan thickness
 * table (concrete/brick/wood/glass/lowe/metal). */
function wallMaterialLabel(key) {
	var names = {
		glass: _('Glass window (4-6 mm)'),
		wood: _('Timber door / gypsum board'),
		brick: _('Brick / block masonry wall'),
		lowe: _('Low-E double glazing'),
		concrete: _('Reinforced concrete shear wall'),
		metal: _('Steel security door')
	};
	return names[key] || key;
}

/* Shared cross-floor attenuation / vertical-offset fields so single-floor
 * coverage and merge panels evaluate the exact same slab loss and dz_m. */
function buildCrossFloorSourceAttrs(fromIdx, toIdx, allItems) {
	var items = allItems || [];
	var fromFl = items[fromIdx] || {}, toFl = items[toIdx] || {};
	var delta = fromIdx - toIdx;
	var hFrom = Number(fromFl.heightM), hTo = Number(toFl.heightM);
	if (!(hFrom > 0)) hFrom = 3;
	if (!(hTo > 0)) hTo = 3;
	return {
		floor_delta: delta,
		slab_loss_db: slabLossBetween(items, fromIdx, toIdx),
		dz_m: Math.abs(delta) * (hFrom + hTo) / 2,
		slab_material: fromFl.slab || toFl.slab || 'concrete'
	};
}

function indexMergeNodes(nodes) {
	var map = Object.create(null);
	(nodes || []).forEach(function(n) {
		if (!n || n.online === false || n.blocked || n.need_re_pair || n.need_admit)
			return;
		var keys = [ n.__topoNodeKey, n.node_id, n.al_mac, n.br_mac,
			n.node_id ? ('n:' + n.node_id) : '', n.al_mac ? ('n:' + n.al_mac) : '' ];
		keys.forEach(function(k) {
			if (k !== null && k !== undefined && k !== '' && !map[String(k)])
				map[String(k)] = n;
		});
	});
	return map;
}

function mergeNodeTxPower(n) {
	var best = Number(n && (n.txpower || n.tx_power || n.txpower_dbm)) || 0;
	(n && Array.isArray(n.radios) ? n.radios : []).forEach(function(r) {
		var t = Number(r && r.txpower);
		if (isFinite(t) && t > best) best = t;
	});
	return best;
}

function buildFloorCoverageInputs(plan, nodes, basePoints) {
	var all = floorplan.listFloors();
	var active = all.active;
	var mergedPoints = {};
	var crossNodes = [];
	var remoteOnly = new Set();
	var nodeMap = indexMergeNodes(nodes);
	all.items.forEach(function(fl, idx) {
		if (idx === active)
			return;
		var posMap = floorplan.getDevicePositions(fl.planId);
		Object.keys(posMap || {}).forEach(function(pk) {
			if (pk.indexOf('c:') === 0)
				return; /* Only AP positions act as cross-floor sources. */
			var p = posMap[pk];
			if (!p || p.auto || !(p.x >= 0) || !(p.y >= 0) || !(p.x <= 1) || !(p.y <= 1))
				return;
			var src = nodeMap[pk] || null;
			if (!src)
				return;
			var xfKey = ('xf' + idx + '_' + pk).slice(0, 90);
			var crossAttrs = buildCrossFloorSourceAttrs(idx, active, all.items);
			var cp = Object.assign({}, src, crossAttrs, {
				__topoNodeKey: xfKey,
				node_id: xfKey,
				clients: [],
				mesh_links: []
			});
			remoteOnly.add(src);
			crossNodes.push(cp);
			mergedPoints[xfKey] = { x: p.x * plan.width, y: p.y * plan.height };
		});
	});
	/* The topology auto-places every AP for display. A manual point on
	 * another floor must not also radiate here from an automatic card. */
	if (remoteOnly.size) {
		var saved = floorplan.getDevicePositions(plan.id) || {};
		Object.keys(saved).forEach(function(k) {
			if (saved[k] && !saved[k].auto)
				remoteOnly.delete(nodeMap[k]);
		});
	}
	Object.keys(basePoints || {}).forEach(function(k) {
		if (!remoteOnly.has(nodeMap[k]))
			mergedPoints[k] = basePoints[k];
	});
	var localNodes = (nodes || []).filter(function(n) { return !remoteOnly.has(n); });
	return { nodes: localNodes.concat(crossNodes), placements: mergedPoints, crossCount: crossNodes.length };
}

function mergeSvgNode(tag, attrs, children) {
	var el = document.createElementNS('http://www.w3.org/2000/svg', tag);
	Object.keys(attrs || {}).forEach(function(k) {
		if (attrs[k] !== null && attrs[k] !== undefined)
			el.setAttribute(k, String(attrs[k]));
	});
	(children || []).forEach(function(c) {
		if (c === null || c === undefined || c === false) return;
		if (typeof c === 'string') el.appendChild(document.createTextNode(c));
		else el.appendChild(c);
	});
	return el;
}

/* Sum slab attenuation between two floor indices (crosses slabs between lo and hi). */
function slabLossBetween(allItems, fromIdx, toIdx) {
	var lo = Math.min(fromIdx, toIdx), hi = Math.max(fromIdx, toIdx), sum = 0;
	for (var k = lo; k < hi; k++) {
		var ref = allItems[k + 1] || allItems[k];
		sum += floorplan.slabAttenuationDb(ref ? ref.slab : 'concrete');
	}
	return sum;
}

function buildFloorMergePanelData(panelIdx, plan, baseNodes, allState) {
	var maxNeighborFloors = 2, maxCrossSources = 12;
	var allItems = (allState && allState.items) || [];
	var placements = {};
	var covNodes = [];
	var markers = [];
	var pw = plan.width || 1000, ph = plan.height || 680;
	var nodeMap = indexMergeNodes(baseNodes);
	var posCache = Object.create(null);
	var localCands = [], crossCands = [];

	allItems.forEach(function(fl, j) {
		if (j !== panelIdx && Math.abs(j - panelIdx) > maxNeighborFloors)
			return;
		var pid = fl.planId;
		if (!(pid in posCache))
			posCache[pid] = floorplan.getDevicePositions(pid) || {};
		var pMap = posCache[pid];
		Object.keys(pMap || {}).forEach(function(pk) {
			if (pk.indexOf('c:') === 0) return;
			var p = pMap[pk];
			if (!p || !(p.x >= 0) || !(p.y >= 0) || !(p.x <= 1) || !(p.y <= 1)) return;
			if (j !== panelIdx && p.auto) return;
			var nodeObj = nodeMap[pk];
			if (!nodeObj) return;
			var cand = { j: j, pk: pk, fl: fl, p: p, nodeObj: nodeObj, dist: Math.abs(j - panelIdx), tx: mergeNodeTxPower(nodeObj) };
			if (j === panelIdx) localCands.push(cand);
			else crossCands.push(cand);
		});
	});

	/* Cross-floor sources: nearest floors first, stronger transmit power on ties,
	 * bounded to a small cap; local floor sources are always kept in full. */
	crossCands.sort(function(a, b) {
		return (a.dist - b.dist) || (b.tx - a.tx) || (a.j - b.j) || (a.pk < b.pk ? -1 : (a.pk > b.pk ? 1 : 0));
	});
	var selected = localCands.concat(crossCands.slice(0, maxCrossSources));
	selected.sort(function(a, b) { return (a.j - b.j) || (a.pk < b.pk ? -1 : (a.pk > b.pk ? 1 : 0)); });

	selected.forEach(function(c) {
		var j = c.j, fl = c.fl, p = c.p, nodeObj = c.nodeObj, pk = c.pk;
		var nx = p.x * pw, ny = p.y * ph;
		var keyFor = j === panelIdx ? pk : ('mxf' + j + '_' + pk).slice(0, 88);
		placements[keyFor] = { x: nx, y: ny };
		if (j === panelIdx) {
			/* Pin __topoNodeKey to keyFor so collectTelemetry's placement lookup
			 * (keyed by __topoNodeKey) always hits placements[keyFor]. */
			covNodes.push(Object.assign({}, nodeObj, { __topoNodeKey: keyFor }));
			markers.push({ x: nx, y: ny, cross: false, fromName: '', floorIdx: j });
		} else {
			var crossAttrs = buildCrossFloorSourceAttrs(j, panelIdx, allItems);
			covNodes.push(Object.assign({}, nodeObj, crossAttrs, {
				__topoNodeKey: keyFor,
				node_id: keyFor,
				clients: [],
				mesh_links: []
			}));
			markers.push({ x: nx, y: ny, cross: true, fromName: fl.name, floorIdx: j });
		}
	});
	return { covNodes: covNodes, placements: placements, markers: markers, localCount: localCands.length, crossCount: covNodes.length - localCands.length };
}

function renderFloorMergePanelSvg(panelIdx, plan, baseNodes, allState) {
	plan = plan || floorplan.getTemplate('studio');
	var W = plan.width || 1000, H = plan.height || 680;
	var isoMode = !!(floorplan.getView3D && floorplan.getView3D() && plan.kind !== 'custom');
	var m = isoMode ? floorplan.isoMatrix(plan) : null;
	var r1 = function(v) { return Math.round(v * 10) / 10; };
	var svg = mergeSvgNode('svg', {
		'class': 'zmesh-topo-svg zmesh-fp-svg zmesh-fp-merge-svg' + (isoMode ? ' zmesh-fp-merge-iso' : ''),
		'viewBox': '0 0 ' + W + ' ' + H,
		'preserveAspectRatio': 'xMidYMid meet',
		'style': 'aspect-ratio:' + W + '/' + H + ';',
		'data-panel-floor': String(panelIdx)
	});
	if (isoMode) svg.setAttribute('data-iso', '1');
	svg._zmeshIsoMatrix = m;
	svg.appendChild(floorplan.buildBackgroundGroup(plan, { iso: isoMode }));
	svg.appendChild(floorplan.buildRoomOverlayGroup(plan, { iso: isoMode }));

	/* Labels live in screen coordinates on top of heat/badges, like the main SVG. */
	var labelLayer = svg.querySelector('.zmesh-fp-label-layer');
	if (labelLayer)
		svg.appendChild(labelLayer);

	var d = buildFloorMergePanelData(panelIdx, plan, baseNodes, allState);
	svg._zmeshMergeData = d;
	svg._zmeshMergePlan = plan;

	function projectXY(x, y) {
		return (isoMode && m) ? floorplan.projectPoint(m, x, y) : { x: x, y: y };
	}

	function applyMarkers() {
		var oldMg = svg.querySelector('.zmesh-fp-merge-markers');
		if (oldMg && oldMg.parentNode) oldMg.parentNode.removeChild(oldMg);
		var mg = mergeSvgNode('g', { 'class': 'zmesh-fp-merge-markers', 'pointer-events': 'none' });
		d.markers.forEach(function(mk) {
			var sp = projectXY(mk.x, mk.y);
			var sx = r1(sp.x), sy = r1(sp.y);
			if (mk.cross) {
				mg.appendChild(mergeSvgNode('circle', {
					'cx': sx, 'cy': sy, 'r': 16,
					'fill': 'rgba(37,99,235,0.12)', 'stroke': '#2563eb', 'stroke-width': 2, 'stroke-dasharray': '4 3',
					'class': 'zmesh-fp-merge-src-cross', 'data-source-floor': String(mk.floorIdx)
				}));
				mg.appendChild(mergeSvgNode('text', {
					'x': sx, 'y': r1(sy - 22), 'text-anchor': 'middle', 'font-size': 10.5, 'font-weight': 700,
					'class': 'zmesh-fp-merge-src-label'
				}, [ mk.fromName + ' AP' ]));
			} else {
				mg.appendChild(mergeSvgNode('circle', {
					'cx': sx, 'cy': sy, 'r': 15,
					'fill': '#1d4ed8', 'stroke': '#ffffff', 'stroke-width': 2.5,
					'class': 'zmesh-fp-merge-src-local', 'data-source-floor': String(mk.floorIdx)
				}));
				mg.appendChild(mergeSvgNode('text', {
					'x': sx, 'y': r1(sy + 4), 'text-anchor': 'middle', 'font-size': 11, 'font-weight': 800,
					'fill': '#ffffff', 'class': 'zmesh-fp-merge-src-local-label'
				}, [ 'Wi' ]));
			}
		});
		if (labelLayer && labelLayer.parentNode === svg)
			svg.insertBefore(mg, labelLayer);
		else
			svg.appendChild(mg);
	}

	function placeLabels() {
		if (!labelLayer) return;
		var obstacles = d.markers.map(function(mk) {
			var sp = projectXY(mk.x, mk.y);
			return { x: sp.x - 22, y: sp.y - (mk.cross ? 34 : 18), w: 44, h: (mk.cross ? 54 : 38) };
		});
		var groups = labelLayer.querySelectorAll('.zmesh-fp-label-group');
		Array.prototype.forEach.call(groups, function(g) {
			var rid = g.getAttribute('data-room-id');
			var rm = null;
			for (var ri = 0; ri < (plan.rooms || []).length; ri++) {
				if (String(plan.rooms[ri].id) === String(rid)) { rm = plan.rooms[ri]; break; }
			}
			var chip = g.querySelector('.zmesh-fp-label-chip');
			var cw = (chip && Number(chip.getAttribute('width'))) || 90;
			var ch = (chip && Number(chip.getAttribute('height'))) || 26;
			var ax = Number(g.getAttribute('data-anchor-x')), ay = Number(g.getAttribute('data-anchor-y'));
			var ox = Number(g.getAttribute('data-origin-x')), oy = Number(g.getAttribute('data-origin-y'));
			if (!isFinite(ox)) ox = ax;
			if (!isFinite(oy)) oy = ay;
			if (!rm || !isFinite(ax) || !isFinite(ay)) return;
			var bestX = Math.max(cw / 2 + 4, Math.min(W - cw / 2 - 4, ax));
			var bestY = Math.max(ch / 2 + 4, Math.min(H - ch / 2 - 4, ay)), bestScore = Infinity;
			for (var ix = 0; ix <= 4; ix++) {
				for (var iy = 0; iy <= 4; iy++) {
					var px = rm.x + rm.w * (0.2 + 0.6 * ix / 4);
					var py = rm.y + rm.h * (0.2 + 0.6 * iy / 4);
					var sp = projectXY(px, py);
					var cx = Math.max(cw / 2 + 4, Math.min(W - cw / 2 - 4, sp.x));
					var cy = Math.max(ch / 2 + 4, Math.min(H - ch / 2 - 4, sp.y));
					var bx = cx - cw / 2, by = cy - ch / 2, overlap = 0;
					for (var oi = 0; oi < obstacles.length; oi++) {
						var o = obstacles[oi];
						var dx = Math.min(bx + cw, o.x + o.w) - Math.max(bx, o.x);
						var dy = Math.min(by + ch, o.y + o.h) - Math.max(by, o.y);
						if (dx > 0 && dy > 0) overlap += dx * dy;
					}
					var score = overlap * 2 + Math.hypot(cx - ax, cy - ay) * 5;
					if (score < bestScore) { bestScore = score; bestX = cx; bestY = cy; }
				}
			}
			g.setAttribute('transform', 'translate(' + r1(bestX - ox) + ' ' + r1(bestY - oy) + ')');
			obstacles.push({ x: bestX - cw / 2, y: bestY - ch / 2, w: cw, h: ch });
		});
		svg.appendChild(labelLayer);
	}

	function clearMergeCoverageLayers() {
		Array.prototype.slice.call(svg.querySelectorAll('.zmesh-fp-coverage-heat, .zmesh-fp-coverage-badges, .zmesh-fp-coverage-links, .zmesh-fp-coverage-legend'))
			.forEach(function(el) { if (el.parentNode) el.parentNode.removeChild(el); });
		svg._zmeshCoverage = null;
		svg._zmeshCovSig = '';
		if (svg.classList) svg.classList.remove('has-coverage');
	}

	function refreshMergeCoverage() {
		var myToken = (svg._zmeshMergeToken || 0) + 1;
		svg._zmeshMergeToken = myToken;
		/* Markers and room labels never depend on the lazy coverage module. */
		applyMarkers();
		placeLabels();
		if (!floorplan.coverageEnabled || !floorplan.coverageEnabled()) {
			clearMergeCoverageLayers();
			return Promise.resolve(false);
		}
		return api.loadCoverage().then(function(covMod) {
			if (myToken !== svg._zmeshMergeToken || svg.isConnected === false)
				return false;
			if (covMod && typeof covMod.refreshSvg === 'function') {
				covMod.refreshSvg(svg, plan, d.covNodes, d.placements);
				applyMarkers();
				placeLabels();
			}
			return !!svg._zmeshCoverage;
		}).catch(function() {
			return false;
		});
	}
	svg._zmeshMergeRefresh = refreshMergeCoverage;
	refreshMergeCoverage();
	return svg;
}

function renderCoverageBar(svg, plan, nodes, viewCtx) {
	var enabled = floorplan.coverageEnabled();
	var id = 'zmesh-fp-cov-toggle-' + (++covToggleSeq);
	var hint = E('span', { 'class': 'zmesh-fp-cov-hint' });
	var input = E('input', { 'type': 'checkbox', 'class': 'zmesh-fp-cov-input', 'id': id });
	input.checked = enabled;
	var label = E('label', {
		'class': 'zmesh-fp-cov-toggle' + (enabled ? ' is-on' : ''),
		'for': id,
		'title': _('Generate a Wi-Fi coverage map from 802.11s signal strength with transmit-power fallback')
	}, [
		input,
		E('span', { 'class': 'zmesh-fp-cov-track' }, [ E('span', { 'class': 'zmesh-fp-cov-thumb' }) ]),
		E('span', { 'class': 'zmesh-fp-cov-label' }, [ _('Coverage Map') ])
	]);

	var covReqToken = 0;
	var activeSvg = svg;
	function refresh() {
		var curSvg = activeSvg;
		if (!curSvg || curSvg.isConnected === false)
			return;
		var myToken = ++covReqToken;
		var points = curSvg._zmeshCoveragePlacements ? curSvg._zmeshCoveragePlacements() : {};
		var inputs = buildFloorCoverageInputs(plan, nodes, points);
		api.refreshCoverage(curSvg, plan, inputs.nodes, inputs.placements).then(function(active) {
			if (myToken !== covReqToken || curSvg.isConnected === false)
				return;
			hint.textContent = !enabled ? '' : (active ?
				_('Coverage generated from 802.11s signal strength (IE / nl80211, power fallback)') +
					(inputs.crossCount ? (' · +' + inputs.crossCount + ' ' + _('cross-floor AP sources')) : '') :
				_('No paired router power or signal strength data available'));
			hint.classList.toggle('is-warn', enabled && !active);
			label.classList.toggle('is-empty', enabled && !active);
		});
	}

	input.addEventListener('change', function() {
		if (!floorplan.setCoverageEnabled(input.checked)) {
			input.checked = enabled;
			ui.addTimeLimitedNotification(null, E('p', {}, _('Unable to save coverage map preference.')), 4000, 'danger');
			return;
		}
		enabled = input.checked;
		label.classList.toggle('is-on', enabled);
		refresh();
	});
	/* LuCI attaches the new SVG after renderContent(), including on a poll. */
	if (enabled && typeof window !== 'undefined' && typeof window.requestAnimationFrame === 'function')
		window.requestAnimationFrame(refresh);

	/* Floor switcher + settings button (only meaningful in multi-floor homes). */
	var flState = floorplan.listFloors();
	var sel = E('select', { 'class': 'zmesh-fp-floor-select', 'aria-label': _('Floor') });
	flState.items.forEach(function(fl, idx) {
		var opt = E('option', { 'value': String(idx) }, [ fl.name ]);
		if (idx === flState.active)
			opt.selected = true;
		sel.appendChild(opt);
	});
	sel.addEventListener('change', function() {
		floorplan.setActiveFloor(Number(sel.value));
		if (viewCtx && viewCtx.view)
			viewCtx.view.mountContent(viewCtx.container, viewCtx.data);
	});
	var activeFl = flState.items[flState.active];
	var metaTxt = _('Floor height') + ' ' + activeFl.heightM + ' m · ' + slabLabel(activeFl.slab, floorplan.slabAttenuationDb(activeFl.slab));
	var settingsBtn = E('button', {
		'type': 'button',
		'class': 'zmesh-btn zmesh-btn-sm zmesh-fp-floor-btn',
		'click': function() {
			if (viewCtx && viewCtx.view)
				viewCtx.view.openFloorSettingsModal(viewCtx.container, viewCtx.data);
		}
	}, _('Floor Settings'));
	var allow3d = plan.kind !== 'custom';
	var view3d = allow3d && floorplan.getView3D && floorplan.getView3D();
	var viewToggleBtn = E('button', {
		'type': 'button',
		'class': 'zmesh-btn zmesh-btn-sm zmesh-fp-view-btn',
		'disabled': allow3d ? null : 'disabled',
		'title': !allow3d ? _('2D Flat View') : (view3d ? _('Switch to 2D flat view') : _('Switch to 3D isometric view')),
		'click': function() {
			if (!allow3d)
				return;
			if (!floorplan.setView3D(!view3d)) {
				ui.addTimeLimitedNotification(null, E('p', {}, _('Unable to save coverage map preference.')), 3000, 'danger');
				return;
			}
			if (viewCtx && viewCtx.view)
				viewCtx.view.mountContent(viewCtx.container, viewCtx.data);
		}
	}, [ view3d ? _('3D Isometric View') : _('2D Flat View') ]);
	var mergePref = floorplan.getFloorMerge ? floorplan.getFloorMerge() : { enabled: false, floors: [flState.active] };
	var mergeAllowed = flState.items.length > 1;
	var mergeOn = mergeAllowed && !!mergePref.enabled;
	var mergeToggleBtn = E('button', {
		'type': 'button',
		'class': 'zmesh-btn zmesh-btn-sm zmesh-fp-merge-btn zmesh-fp-floor-merge-toggle' + (mergeOn ? ' is-on' : ''),
		'data-floor-merge': '1',
		'disabled': mergeAllowed ? null : 'disabled',
		'aria-pressed': mergeOn ? 'true' : 'false',
		'title': mergeAllowed ? _('View multiple floors together with cross-floor router coverage') : _('Merge floors requires at least 2 floors'),
		'click': function() {
			if (!mergeAllowed || mergeToggleBtn.disabled)
				return;
			var on = !floorplan.getFloorMerge().enabled;
			if (!floorplan.setFloorMerge(on, mergePref.floors)) {
				ui.addTimeLimitedNotification(null, E('p', {}, [_('Unable to save coverage map preference.')]), 3000, 'danger');
				return;
			}
			if (viewCtx && viewCtx.view)
				viewCtx.view.mountContent(viewCtx.container, viewCtx.data);
		}
	}, [ mergeOn ? _('Merge Floors: On') : _('Merge Floors') ]);
	mergeToggleBtn.disabled = !mergeAllowed;
	var mergeChipsWrap = E('span', { 'class': 'zmesh-fp-merge-chips' });
	if (mergeOn) {
		flState.items.forEach(function(fl, idx) {
			var isSel = mergePref.floors.indexOf(idx) >= 0;
			var chip = E('button', {
				'type': 'button',
				'class': 'zmesh-fp-merge-chip' + (isSel ? ' is-sel' : ''),
				'data-merge-floor': String(idx),
				'aria-pressed': isSel ? 'true' : 'false',
				'click': function() {
					var next = mergePref.floors.filter(function(v) { return v !== idx; });
					if (mergePref.floors.indexOf(idx) < 0) next.push(idx);
					if (!next.length) return;
					floorplan.setFloorMerge(true, next);
					if (viewCtx && viewCtx.view)
						viewCtx.view.mountContent(viewCtx.container, viewCtx.data);
				}
			}, [ (isSel ? '✓ ' : '') + fl.name ]);
			mergeChipsWrap.appendChild(chip);
		});
	}

	var zoomCur = (svg && typeof svg._zmeshZoom === 'number') ? svg._zmeshZoom : 1;
	var zoomValBtn = E('button', {
		'type': 'button',
		'class': 'zmesh-btn zmesh-btn-sm zmesh-fp-zoom-val',
		'title': _('Reset room zoom'),
		'click': function() {
			if (!activeSvg || typeof activeSvg._zmeshSetZoom !== 'function') return;
			zoomCur = activeSvg._zmeshSetZoom(1);
			syncZoomBtns();
		}
	}, [ Math.round(zoomCur * 100) + '%' ]);
	var zoomOutBtn = E('button', {
		'type': 'button',
		'class': 'zmesh-btn zmesh-btn-sm zmesh-fp-zoom-btn',
		'aria-label': _('Zoom out rooms (keep device size)'),
		'title': _('Zoom out rooms (keep device size)'),
		'click': function() {
			if (!activeSvg || typeof activeSvg._zmeshSetZoom !== 'function') return;
			zoomCur = activeSvg._zmeshSetZoom(zoomCur - 0.2);
			syncZoomBtns();
		}
	}, [ '−' ]);
	var zoomInBtn = E('button', {
		'type': 'button',
		'class': 'zmesh-btn zmesh-btn-sm zmesh-fp-zoom-btn',
		'aria-label': _('Zoom in rooms (keep device size)'),
		'title': _('Zoom in rooms (keep device size)'),
		'click': function() {
			if (!activeSvg || typeof activeSvg._zmeshSetZoom !== 'function') return;
			zoomCur = activeSvg._zmeshSetZoom(zoomCur + 0.2);
			syncZoomBtns();
		}
	}, [ '+' ]);
	function syncZoomBtns() {
		zoomValBtn.textContent = Math.round(zoomCur * 100) + '%';
		zoomOutBtn.disabled = !activeSvg || typeof activeSvg._zmeshSetZoom !== 'function' || zoomCur <= 0.81;
		zoomInBtn.disabled = !activeSvg || typeof activeSvg._zmeshSetZoom !== 'function' || zoomCur >= 2.39;
	}
	syncZoomBtns();
	var zoomGroup = E('span', { 'class': 'zmesh-fp-zoom-group' }, [ zoomOutBtn, zoomValBtn, zoomInBtn ]);

	var camBar = null;
	var camBtns = {};
	var camReadout = null;
	var CAM_DEFAULT = { yaw: 45, pitch: 30, zoom: 1, panX: 0, panY: 0 };
	function notifyCamSaveFail() {
		try {
			if (typeof ui !== 'undefined' && ui && typeof ui.addTimeLimitedNotification === 'function')
				ui.addTimeLimitedNotification(null, E('p', {}, _('Unable to save 3D view preference.')), 3000, 'danger');
		} catch (e) {}
	}
	function readCam() {
		var cur = null;
		try {
			cur = (floorplan.getView3DCamera && floorplan.getView3DCamera()) || null;
		} catch (e) {
			cur = null;
		}
		var out = { yaw: CAM_DEFAULT.yaw, pitch: CAM_DEFAULT.pitch, zoom: CAM_DEFAULT.zoom, panX: CAM_DEFAULT.panX, panY: CAM_DEFAULT.panY };
		if (cur && typeof cur === 'object') {
			if (isFinite(Number(cur.yaw))) out.yaw = Number(cur.yaw);
			if (isFinite(Number(cur.pitch))) out.pitch = Number(cur.pitch);
			if (isFinite(Number(cur.zoom))) out.zoom = Number(cur.zoom);
			if (isFinite(Number(cur.panX))) out.panX = Number(cur.panX);
			if (isFinite(Number(cur.panY))) out.panY = Number(cur.panY);
		}
		return out;
	}
	function computeFitPressed() {
		var v = viewCtx && viewCtx.view;
		if (!v) return false;
		if (v.topoExpanded) return true;
		var tw = (viewCtx && viewCtx.container) ? viewCtx.container.querySelector('.zmesh-topo-wrap') : null;
		if (tw) return !(tw.classList && tw.classList.contains('zmesh-topo-capped'));
		return true;
	}
	function updateCamButtons() {
		if (!camBar) return;
		var cam = readCam();
		if (camReadout)
			camReadout.textContent = Math.round(cam.yaw) + '° / ' + Math.round(cam.pitch) + '° / ' + cam.zoom.toFixed(2) + '×';
		var dis = {
			'tilt-up': cam.pitch >= 45,
			'tilt-down': cam.pitch <= 5,
			'zoom-in': cam.zoom >= 3,
			'zoom-out': cam.zoom <= 0.4,
			'pan-left': cam.panX <= -900,
			'pan-right': cam.panX >= 900,
			'pan-up': cam.panY <= -900,
			'pan-down': cam.panY >= 900
		};
		Object.keys(dis).forEach(function(k) {
			if (camBtns[k]) camBtns[k].disabled = !!dis[k];
		});
		if (camBtns['fit-height'])
			camBtns['fit-height'].setAttribute('aria-pressed', computeFitPressed() ? 'true' : 'false');
	}
	function handleCamClick(id) {
		if (!camBar) return;
		if (id === 'fit-height') {
			/* Toggles the single-view topo wrap between collapsed and
			 * full-height without rebuilding the whole 3D content. */
			if (viewCtx && viewCtx.view && viewCtx.container) {
				viewCtx.view.topoExpanded = !viewCtx.view.topoExpanded;
				var tw = viewCtx.container.querySelector('.zmesh-topo-wrap');
				if (tw)
					viewCtx.view.syncTopoWrapUi(tw, tw.querySelector('.zmesh-topo-svg'),
						viewCtx.view.topoToggleBtn || viewCtx.container.querySelector('.zmesh-btn-topo-toggle'),
						tw.clientWidth);
			}
			updateCamButtons();
			return;
		}
		var ok = true;
		if (id === 'cam-reset') {
			ok = floorplan.resetView3DCamera ? floorplan.resetView3DCamera() : false;
		} else if (id === 'preset-top' || id === 'preset-iso' || id === 'preset-low') {
			ok = floorplan.applyView3DPreset ? floorplan.applyView3DPreset(id.slice(7)) : false;
		} else {
			var cam = readCam();
			if (id === 'yaw-left') cam.yaw -= 45;
			else if (id === 'yaw-fine-left') cam.yaw -= 15;
			else if (id === 'yaw-fine-right') cam.yaw += 15;
			else if (id === 'yaw-right') cam.yaw += 45;
			else if (id === 'tilt-up') cam.pitch += 10;
			else if (id === 'tilt-down') cam.pitch -= 10;
			else if (id === 'zoom-in') cam.zoom *= 1.15;
			else if (id === 'zoom-out') cam.zoom /= 1.15;
			else if (id === 'pan-left') cam.panX -= 60;
			else if (id === 'pan-right') cam.panX += 60;
			else if (id === 'pan-up') cam.panY -= 60;
			else if (id === 'pan-down') cam.panY += 60;
			ok = floorplan.setView3DCamera(cam);
		}
		if (ok === false)
			notifyCamSaveFail();
		updateCamButtons();
		/* Lightweight projection-only refresh keeps the 3D camera smooth;
		 * fall back to a full remount for older callers/tests. */
		if (viewCtx && viewCtx.refresh3DProjection)
			viewCtx.refresh3DProjection();
		else if (viewCtx && viewCtx.view)
			viewCtx.view.mountContent(viewCtx.container, viewCtx.data);
	}
	if (allow3d && view3d && floorplan.getView3DCamera) {
		var CAM_BTN_CLS = 'zmesh-btn zmesh-btn-sm zmesh-fp-cam-btn';
		var camGroups = [
			{ grp: 'yaw', items: [
				[ 'yaw-left', '\u21ba', _('Rotate 3D view left 45 degrees') ],
				[ 'yaw-fine-left', '\u2039', _('Rotate 3D view left 15 degrees') ],
				[ 'yaw-fine-right', '\u203a', _('Rotate 3D view right 15 degrees') ],
				[ 'yaw-right', '\u21bb', _('Rotate 3D view right 45 degrees') ]
			] },
			{ grp: 'tilt', items: [
				[ 'tilt-up', '\u2191', _('Tilt 3D view more overhead') ],
				[ 'tilt-down', '\u2193', _('Tilt 3D view lower for stronger depth') ]
			] },
			{ grp: 'pan', items: [
				[ 'pan-left', '\u21e6', _('Pan 3D view left') ],
				[ 'pan-up', '\u21e7', _('Pan 3D view up') ],
				[ 'pan-down', '\u21e9', _('Pan 3D view down') ],
				[ 'pan-right', '\u21e8', _('Pan 3D view right') ]
			] },
			{ grp: 'zoom', items: [
				[ 'zoom-in', '\uD83D\uDD0D+', _('Zoom in 3D view') ],
				[ 'zoom-out', '\uD83D\uDD0D\u2212', _('Zoom out 3D view') ]
			] },
			{ grp: 'preset', items: [
				[ 'preset-top', _('Top'), _('Top-down view preset') ],
				[ 'preset-iso', _('Iso'), _('Isometric view preset') ],
				[ 'preset-low', _('Low'), _('Low-angle view preset') ]
			] },
			{ grp: 'view', items: (mergeOn ? [] : [ [ 'fit-height', '\u21d5', _('Expand or collapse 3D view height') ] ]).concat([
				[ 'cam-reset', '\u2302', _('Reset 3D view to default isometric angle') ]
			]) }
		];
		var camGroupEls = camGroups.map(function(g) {
			var grpEl = E('span', { 'class': 'zmesh-fp-cam-grp', 'data-grp': g.grp });
			g.items.forEach(function(a) {
				var attrs = {
					'type': 'button',
					'class': CAM_BTN_CLS + (g.grp === 'preset' ? ' zmesh-fp-cam-preset' : ''),
					'data-cam': a[0],
					'title': a[2],
					'aria-label': a[2],
					'click': function() { handleCamClick(a[0]); }
				};
				if (a[0] === 'fit-height')
					attrs['aria-pressed'] = 'false';
				var btn = E('button', attrs, [ a[1] ]);
				camBtns[a[0]] = btn;
				grpEl.appendChild(btn);
			});
			return grpEl;
		});
		camReadout = E('span', {
			'class': 'zmesh-fp-cam-readout',
			'aria-live': 'polite',
			'aria-label': _('3D view angles and zoom')
		}, [ '45° / 30° / 1.00×' ]);
		camBar = E('div', { 'class': 'zmesh-fp-cam-bar', 'role': 'group', 'aria-label': _('3D View Controls') },
			camGroupEls.concat([ camReadout ]));
		updateCamButtons();
	}
	var floorBar = E('div', { 'class': 'zmesh-fp-floor-bar' }, [
		mergeToggleBtn,
		mergeChipsWrap,
		viewToggleBtn,
		E('span', { 'class': 'zmesh-fp-grp-lbl' }, [ _('Room zoom') ]),
		zoomGroup,
		camBar ? E('span', { 'class': 'zmesh-fp-grp-lbl' }, [ _('3D view') ]) : '',
		camBar || '',
		E('span', { 'class': 'zmesh-fp-floor-lbl' }, [ _('Floor') ]),
		sel,
		settingsBtn,
		E('span', { 'class': 'zmesh-fp-floor-meta' }, [ metaTxt ])
	]);

	return {
		refresh: refresh,
		/* Lets a lightweight 3D re-render retarget coverage refresh at the
		 * replacement SVG without rebuilding the whole bar. The room zoom
		 * group follows the active SVG registry too. */
		_zmeshSetActiveSvg: function(nextSvg) {
			activeSvg = nextSvg;
			zoomCur = (nextSvg && typeof nextSvg._zmeshZoom === 'number') ? nextSvg._zmeshZoom : 1;
			syncZoomBtns();
		},
		_zmeshRefreshCoverage: refresh,
		_zmeshUpdateCamButtons: function() { if (camBar) updateCamButtons(); },
		node: E('div', { 'class': 'zmesh-fp-top-bars' }, [
			floorBar,
			E('div', { 'class': 'zmesh-fp-cov-bar' }, [
				E('span', { 'class': 'zmesh-fp-cov-count' }, [ _('Placed devices: %d').format(nodes.length) ]),
				E('span', { 'class': 'zmesh-fp-cov-ctrl' }, [ label, hint ])
			])
		])
	};
}

/* Poll only rebuilds the DOM when the dashboard payload actually changes.
 * A deterministic, key-sorted digest avoids both full DOM churn on identical
 * 5s polls and spurious rebuilds from differing JSON key order. */
var VOLATILE_KEYS = {
	timestamp: 1, ts: 1, now: 1, query_time: 1, elapsed: 1, elapsed_ms: 1
};
/* RSSI readings quantised to 3 dB buckets for the rebuild digest only (the UI
 * still renders exact telemetry); ±1 dB RF jitter no longer rebuilds the page. */
var RSSI_DIGEST_KEYS = { signal: 1, rssi: 1, rssi_dbm: 1, signal_dbm: 1 };
function stableDigest(v, depth, budget) {
	if (depth > 12 || v === null || v === undefined)
		return 'n';
	if (++budget.n > 6000)
		return '!';
	var t = typeof v;
	if (t === 'number' || t === 'boolean')
		return String(v);
	if (t === 'string')
		return v.length + ':' + v;
	if (Array.isArray(v)) {
		var parts = [];
		for (var i = 0; i < v.length; i++)
			parts.push(stableDigest(v[i], depth + 1, budget));
		return '[' + v.length + ':' + parts.join(',') + ']';
	}
	if (t === 'object') {
		var keys = Object.keys(v).sort();
		var fields = [];
		for (var k = 0; k < keys.length; k++) {
			var key = keys[k];
			if (VOLATILE_KEYS[key])
				continue;
			var val = v[key];
			if (RSSI_DIGEST_KEYS[key] && typeof val === 'number' && isFinite(val))
				val = Math.round(val / 3) * 3;
			fields.push(key.length + ':' + key + '=' + stableDigest(val, depth + 1, budget));
		}
		return '{' + fields.join(',') + '}';
	}
	return 'x';
}
var TOPO_DIGEST_KEYS = [
	'zmesh.topo.layout.v1',
	'zmesh.topo.style.v1',
	'zmesh.topo.pos.v1.modern',
	'zmesh.topo.pos.v1.classic',
	'zmesh.fp.plan.v1',
	'zmesh.fp.pos.v2',
	'zmesh.fp.edit.v1',
	'zmesh.fp.custom.v1',
	'zmesh.fp.expanded.v1',
	'zmesh.fp.groups.v1',
	'zmesh.fp.coverage.v1',
	'zmesh.fp.floors.v1'
];

function topoStoreDigest() {
	if (!floorplan || typeof floorplan.storeGet !== 'function')
		return '';
	var h = 5381;
	var len = 0;
	for (var i = 0; i < TOPO_DIGEST_KEYS.length; i++) {
		var k = TOPO_DIGEST_KEYS[i];
		var v = floorplan.storeGet(k);
		if (typeof v !== 'string')
			continue;
		len += k.length + v.length + 2;
		for (var j = 0; j < k.length; j++)
			h = ((h * 33) ^ k.charCodeAt(j)) >>> 0;
		h = ((h * 33) ^ 61) >>> 0;
		for (var j2 = 0; j2 < v.length; j2++)
			h = ((h * 33) ^ v.charCodeAt(j2)) >>> 0;
		h = ((h * 33) ^ 30) >>> 0;
	}
	return len + ':' + h.toString(36);
}

function dashboardDigest(d) {
	try {
		var s = stableDigest(d, 0, { n: 0 });
		var h = 5381;
		for (var i = 0; i < s.length; i++)
			h = ((h * 33) ^ s.charCodeAt(i)) >>> 0;
		return s.length + ':' + h.toString(36) + '|' + topoStoreDigest();
	} catch (e) {
		return '';
	}
}

return view.extend({
	busy: false,
	refreshSeq: 0,
	lastDigest: '',
	pairRemainLocal: 0,
	clientFilter: 'all',
	topoScrollTop: 0,
	topoScrollLeft: 0,
	topoCustomHeight: '',
	topoExpanded: false,
	roamTraceExpanded: false,
	topoLastResizeAt: 0,
	topoResizeObserver: null,

	formatFtReason: function(reason) {
		var r = api.cleanUiText(reason || '', 160);
		if (r === 'mixed' || r === 'local_bss')
			return _('Based on the primary Wi-Fi networks running on this device');
		if (r === 'unavailable')
			return _('No complete 802.11r runtime data is available');
		if (r === 'none' || r === 'forced_on')
			return '';
		if (r === 'disabled_by_config')
			return _('Disabled by user configuration');
		if (r === 'boot_grace_hetero')
			return _('60s boot convergence hold (awaiting heterogeneous child nodes)');
		if (r === 'mtwifi_sae_unsupported')
			return _('Auto-avoided: closed-source mtwifi lacks FT-SAE key-holder sync');
		if (r === 'encryption_open')
			return _('Open Wi-Fi requires no 802.11r FT key exchange');
		if (r === 'forced_on_zte')
			return _('On, stock ZTE nodes included');
		if (r === 'forced_on_zte_no_sae')
			return _('On, but not on stock ZTE nodes: they only work with WPA2 encryption');
		if (r.indexOf('forced_on_with_hetero:') === 0)
			return _('Forced ON while heterogeneous node present') + ' (' + api.cleanUiText(r.slice(22), 48) + ')';
		if (r.indexOf('hetero_proto:') === 0)
			return _('Auto-avoided for heterogeneous node') + ' (' + api.cleanUiText(r.slice(13), 48) + ')';
		return api.cleanUiText(r, 96);
	},

	renderRoamingEngineCard: function(d, container) {
		var self = this;
		var re = (d && d.roam_engine) || {};
		var dp = re.datapath || {};
		var st = re.steering || {};
		var cands = Array.isArray(re.nr_candidates) ? re.nr_candidates : [];
		var evs = Array.isArray(re.recent_events) ? re.recent_events : [];
		var npuFlushes = Number(dp.npu_roam_flushes || 0);
		var npuFdb = Number(dp.npu_flushed_fdb || (d.roam_stats && d.roam_stats.flushed_fdb) || 0);
		var npuFlows = Number(dp.npu_flushed_flows || (d.roam_stats && d.roam_stats.flushed_flows) || 0);
		var fdbFlushes = Number(dp.fdb_flushes || 0);
		var rarpSent = Number(dp.rarp_sent || 0);
		var softBtm = Number(st.soft_btm_sent || 0);
		var hardBtm = Number(st.hard_btm_sent || 0);
		var btmOk = Number(st.btm_accepted || 0);
		var btmRej = Number(st.btm_rejected || 0);

		var ftPill = api.ftRuntimePill(re, true);
		var kvPill = (re.roam_11k !== false && re.roam_11v !== false) ?
			api.pill('accent', _('802.11k/v Active') + ' · ' + cands.length + ' ' + _('BSSIDs')) :
			api.pill('muted', _('802.11k/v Partial'));

		var toggleBtn = E('button', {
			'type': 'button',
			'class': 'zmesh-btn zmesh-btn-sm',
			'click': function() {
				self.roamTraceExpanded = !self.roamTraceExpanded;
				self.mountContent(container, d);
			}
		}, [ (self.roamTraceExpanded ? _('Hide Roam Trace') : _('Show Roam Trace')) + ' (' + evs.length + ')' ]);

		var traceBlock = '';
		if (self.roamTraceExpanded) {
			traceBlock = evs.length ? E('div', { 'class': 'zmesh-table-wrap', 'style': 'margin-top:10px;' }, [
				E('table', { 'class': 'zmesh-table' }, [
					E('thead', {}, E('tr', {}, [
						E('th', {}, _('Event')),
						E('th', {}, _('Client MAC')),
						E('th', {}, _('Source BSSID')),
						E('th', {}, _('Target BSSID')),
						E('th', {}, _('Signal'))
					])),
					E('tbody', {}, evs.map(function(ev) {
						var act = String(ev.action || 'roam');
						var tone = (act === 'btm_reject') ? 'warn' : ((act === 'hard_btm') ? 'accent' : 'ok');
						var rssiTxt = (ev.rssi_dbm !== undefined && Number(ev.rssi_dbm) > -120) ? (String(ev.rssi_dbm) + ' dBm') : '-';
						return E('tr', {}, [
							E('td', {}, api.pill(tone, act)),
							E('td', { 'style': 'font-family:var(--zmesh-mono);' }, [ api.safeMac(ev.sta_mac) || '-' ]),
							E('td', { 'style': 'font-family:var(--zmesh-mono);' }, [ api.safeMac(ev.src_bssid) || '-' ]),
							E('td', { 'style': 'font-family:var(--zmesh-mono);' }, [ api.safeMac(ev.dst_bssid) || '-' ]),
							E('td', { 'style': 'font-family:var(--zmesh-mono);' }, [ rssiTxt ])
						]);
					}))
				])
			]) : E('div', { 'class': 'zmesh-sub', 'style': 'margin-top:10px;' }, _('No recent roaming or BTM steering events recorded yet.'));
		}

		return E('div', { 'class': 'zmesh-card' }, [
			E('div', { 'class': 'zmesh-head' }, [
				E('div', {}, [
					E('h3', { 'class': 'zmesh-title' }, _('Seamless Roaming Engine')),
					E('div', { 'class': 'zmesh-sub' }, [ self.formatFtReason(re.ft_block_reason) ])
				]),
				E('div', { 'style': 'display:flex;gap:6px;flex-wrap:wrap;align-items:center;' }, [
					kvPill,
					ftPill,
					toggleBtn
				])
			]),
			E('div', { 'class': 'zmesh-roam-kpis' }, [
				E('div', { 'class': 'zmesh-roam-kpi' }, [
					E('div', { 'class': 'zmesh-roam-kpi-label' }, _('802.11k/v Neighbor Pool')),
					E('div', { 'class': 'zmesh-roam-kpi-val' }, [ String(cands.length) + ' ' + _('VAPs') ]),
					E('div', { 'class': 'zmesh-roam-kpi-note' }, [ _('Hysteresis') + ' ' + String(re.roam_hysteresis || 8) + ' dB · ' + (re.roam_auto_steer !== false ? _('Auto-Steer ON') : _('Auto-Steer OFF')) ])
				]),
				E('div', { 'class': 'zmesh-roam-kpi' }, [
					E('div', { 'class': 'zmesh-roam-kpi-label' }, _('L0 <1ms Zero-Blackhole Flush')),
					E('div', { 'class': 'zmesh-roam-kpi-val' }, [ 'NPU ' + npuFlushes + ' / FDB ' + fdbFlushes ]),
					E('div', { 'class': 'zmesh-roam-kpi-note' }, [ 'SDT ' + npuFdb + ' · Flow ' + npuFlows + ' · RARP ' + rarpSent ])
				]),
				E('div', { 'class': 'zmesh-roam-kpi' }, [
					E('div', { 'class': 'zmesh-roam-kpi-label' }, _('L2 Two-Phase BTM Steering')),
					E('div', { 'class': 'zmesh-roam-kpi-val' }, [ _('Soft') + ' ' + softBtm + ' / ' + _('Hard') + ' ' + hardBtm ]),
					E('div', { 'class': 'zmesh-roam-kpi-note' }, [ _('Accepted') + ' ' + btmOk + ' · ' + _('Backoff') + ' ' + btmRej ])
				])
			]),
			traceBlock
		]);
	},

	estimateTopoOverflow: function(svg, availW) {
		var natW = Number(svg && svg.getAttribute('data-natural-w')) || 720;
		var natH = Number(svg && svg.getAttribute('data-natural-h')) || 180;
		var innerW = (availW && availW > 24) ? (availW - 24) : natW;
		var effW = Math.min(natW, Math.max(1, innerW));
		var estH = Math.ceil(natH * (effW / natW)) + 26;
		var vh = (typeof window !== 'undefined' && window.innerHeight) ? window.innerHeight : 900;
		var capPx = Math.max(200, Math.floor(vh * 0.7));
		return estH > capPx;
	},

	syncTopoWrapUi: function(wrap, svg, toggleBtn, availW) {
		if (!wrap || !svg)
			return;
		var w = (availW && availW > 0) ? availW : (wrap.clientWidth || 0);
		var overflows = this.estimateTopoOverflow(svg, w);
		if (this.topoCustomHeight) {
			wrap.classList.remove('zmesh-topo-capped');
			wrap.style.height = this.topoCustomHeight;
			this.topoCustomHeight = wrap.style.height;
		} else if (this.topoExpanded || !overflows) {
			wrap.classList.remove('zmesh-topo-capped');
			wrap.style.height = '';
		} else {
			wrap.style.height = '';
			wrap.classList.add('zmesh-topo-capped');
		}
		if (toggleBtn) {
			if (this.topoCustomHeight) {
				toggleBtn.textContent = _('Default Height');
				toggleBtn.style.display = '';
			} else if (overflows) {
				toggleBtn.textContent = this.topoExpanded ? _('Collapse Height') : _('Expand View');
				toggleBtn.style.display = '';
			} else {
				toggleBtn.style.display = 'none';
			}
		}
	},

	attachTopoWrap: function(container) {
		var self = this;
		var wrap = container ? container.querySelector('.zmesh-topo-wrap') : null;
		if (!wrap)
			return;
		var svg = wrap.querySelector('.zmesh-topo-svg');
		var toggleBtn = container.querySelector('.zmesh-btn-topo-toggle');
		if (wrap.clientWidth > 0) {
			this.syncTopoWrapUi(wrap, svg, toggleBtn, wrap.clientWidth);
		} else if (typeof window !== 'undefined' && typeof window.requestAnimationFrame === 'function') {
			window.requestAnimationFrame(function() {
				if (wrap.isConnected)
					self.syncTopoWrapUi(wrap, svg, toggleBtn, wrap.clientWidth);
			});
		}
		if (this._zmeshCovBar && this._zmeshCovBar._zmeshUpdateCamButtons)
			this._zmeshCovBar._zmeshUpdateCamButtons();
		if (this.topoScrollTop > 0)
			wrap.scrollTop = this.topoScrollTop;
		if (this.topoScrollLeft > 0)
			wrap.scrollLeft = this.topoScrollLeft;
		if (typeof ResizeObserver === 'function') {
			/* Reuse one ResizeObserver instance across DOM refreshes; only the
			 * observed wrap node changes. */
			this.topoWrapEl = wrap;
			this.topoToggleBtn = toggleBtn;
			if (!this.topoResizeObserver) {
				this.topoResizeObserver = new ResizeObserver(function() {
					var w = self.topoWrapEl;
					if (!w || !w.isConnected)
						return;
					if (w.style.height && w.style.height !== self.topoCustomHeight) {
						self.topoCustomHeight = w.style.height;
						self.topoExpanded = false;
						self.topoLastResizeAt = Date.now();
						w.classList.remove('zmesh-topo-capped');
						var btn = self.topoToggleBtn;
						if (btn) {
							btn.textContent = _('Default Height');
							btn.style.display = '';
						}
					}
				});
			} else {
				this.topoResizeObserver.disconnect();
			}
			this.topoResizeObserver.observe(wrap);
		}
	},

	mountContent: function(container, d, digest) {
		this.lastDashboard = d;
		this.lastDigest = digest || dashboardDigest(d);
		var prevWrap = container ? container.querySelector('.zmesh-topo-wrap') : null;
		if (prevWrap) {
			this.topoScrollTop = prevWrap.scrollTop || 0;
			this.topoScrollLeft = prevWrap.scrollLeft || 0;
			if (prevWrap.style.height)
				this.topoCustomHeight = prevWrap.style.height;
		}
		if (this.topoResizeObserver)
			this.topoResizeObserver.disconnect();
		dom.content(container, this.renderContent(d, container));
		this.attachTopoWrap(container);
		if (this.pairRemainLocal > 0)
			this.startWpsTicker(container);
		else
			this.stopWpsTicker();
	},

	load: function() {
		var self = this;
		api.ensureCss();
		var i18nP = api.ensureI18n();
		var dataP = Promise.all([
			api.getDashboard(),
			L.resolveDefault(api.getAcOverview(), null),
			L.resolveDefault(api.ensureTopoStore(true), null)
		]).then(function(res) {
			var d = res[0] || {};
			if (res[1] && typeof res[1] === 'object') {
				d.ac_overview = res[1];
				self._acOverviewCache = res[1];
			}
			return d;
		});
		self._lastTopoStoreForceTs = Date.now();
		self._lastAcOverviewTs = Date.now();
		return Promise.all([i18nP, dataP]).then(function(r) { return r[1]; });
	},

	showNodeDetailModal: function(node, container, allNodes) {
		var self = this;
		var aliasInput = E('input', {
			'type': 'text',
			'class': 'zmesh-input zmesh-input-sm',
			'maxlength': '32',
			'value': node.custom_alias || '',
			'placeholder': (_('Default:') + ' ') + (node.alias || node.hostname || node.node_id) + _('(leave empty to restore default)'),
			'style': 'flex:1;min-width:160px;'
		});
		var errEl = E('div', { 'class': 'alert-message danger', 'style': 'display:none;margin-bottom:10px;' });
		var saveAliasBtn = E('button', {
			'type': 'button',
			'class': 'btn zmesh-btn zmesh-btn-primary'
		}, _('Save Alias'));
		var doSaveAlias = function() {
			if (saveAliasBtn.disabled)
				return;
			errEl.style.display = 'none';
			saveAliasBtn.disabled = true;
			saveAliasBtn.textContent = _('Saving...');
			api.saveNodeOverride({
				node_id: node.node_id,
				alias: aliasInput.value.trim(),
				alias_only: true
			}).then(function(res) {
				saveAliasBtn.disabled = false;
				saveAliasBtn.textContent = _('Save Alias');
				if (res && res.ok === false) {
					errEl.textContent = res.error || _('Failed to save node alias');
					errEl.style.display = '';
					return;
				}
				ui.hideModal();
				ui.addTimeLimitedNotification(null, E('p', {}, _('Node alias updated and synced to node settings and overview')), 3000, 'notice');
				if (container)
					self.refresh(container);
			}).catch(function(err) {
				saveAliasBtn.disabled = false;
				saveAliasBtn.textContent = _('Save Alias');
				errEl.textContent = _('Save failed:') + ' ' + api.safeErrorText(err, _('Operation failed. Please try again.'));
				errEl.style.display = '';
			});
		};
		saveAliasBtn.addEventListener('click', doSaveAlias);
		aliasInput.addEventListener('keydown', function(ev) {
			if (ev.key === 'Enter') {
				ev.preventDefault();
				doSaveAlias();
			}
		});

		var nodeCaps = node.capabilities || {};
		var canLed = !!nodeCaps.led && node.online !== false;
		var ledPills = [];
		if (node.light_state === 1)
			ledPills.push(api.pill('ok', _('Device LED: On')));
		else if (node.light_state === 0)
			ledPills.push(api.pill('muted', _('Device LED: Off (Night)')));
		var utilVal = (node.chan_util_pct !== null && node.chan_util_pct !== undefined) ? Number(node.chan_util_pct) : 0;
		if (!(utilVal > 0) && Array.isArray(node.radios)) {
			node.radios.forEach(function(r) {
				var rv = Number(r && r.chan_util_pct ? r.chan_util_pct : 0);
				if (rv > utilVal)
					utilVal = rv;
			});
		}
		if (utilVal > 0)
			ledPills.push(api.pill(utilVal >= 75 ? 'warn' : 'cyan', (_('Airtime') + ' ') + utilVal + '%'));

		var quickCtrlRow = [
			E('span', { 'style': 'font-size:12.5px;font-weight:600;white-space:nowrap;' }, _('Custom Alias')),
			aliasInput,
			saveAliasBtn
		];
		if (canLed) {
			var nextLedOn = (node.light_state === 0);
			var ledBtn = E('button', {
				'type': 'button',
				'class': 'btn zmesh-btn',
				'click': function() {
					errEl.style.display = 'none';
					ledBtn.disabled = true;
					api.meshAction({
						cmd: nextLedOn ? 'led_on' : 'led_off',
						node_id: node.node_id
					}).then(function(r) {
						ledBtn.disabled = false;
						if (r && r.ok === false) {
							errEl.textContent = r.error || _('Failed to toggle LED');
							errEl.style.display = '';
							return;
						}
						node.light_state = nextLedOn ? 1 : 0;
						ui.hideModal();
						ui.addTimeLimitedNotification(null, E('p', {}, [ _('Dispatched to [') + (node.alias || node.hostname || node.node_id) + (_(']') + ' ') + (nextLedOn ? _('LED On') : _('Night LED Off')) + (' ' + _('command')) ]), 3000, 'notice');
						if (container)
							self.refresh(container);
					}).catch(function(err) {
						ledBtn.disabled = false;
						errEl.textContent = api.safeErrorText(err, _('Operation failed. Please try again.'));
						errEl.style.display = '';
					});
				}
			}, [ (node.light_state === 1) ? _('Night LED Off') : ((node.light_state === 0) ? _('Restore LED On') : _('Toggle LED')) ]);
			quickCtrlRow.push(ledBtn);
		}

		var blocks = [
			errEl,
			E('div', { 'style': 'display:flex;align-items:center;gap:6px;flex-wrap:wrap;margin-bottom:6px;' }, [
				E('span', { 'class': 'zmesh-sub' }, [
					(_('Vendor Model:') + ' ') + (node.oem_name || node.model || '-') +
					(' ' + _('| Protocol:') + ' ') + api.protoTag(node) +
					(node.fw_ver ? ((' ' + _('| Firmware:') + ' ') + node.fw_ver) : '') +
					(' ' + _('| Management IP:') + ' ') + (node.ip || '-') ])
			].concat(ledPills)),
			(Array.isArray(node.ports) && node.ports.length) ? E('div', { 'style': 'margin:8px 0 10px;' }, [
				E('div', { 'class': 'zmesh-sub', 'style': 'margin-bottom:5px;font-weight:600;' }, _('Physical Port Status & Link Rate')),
				api.renderPortStrip(node.ports)
			]) : '',
			E('div', { 'style': 'display:flex;align-items:center;gap:8px;flex-wrap:wrap;margin:10px 0 14px;padding:10px 12px;background:var(--zmesh-surface-alt);border:1px solid var(--zmesh-border);border-radius:var(--zmesh-radius-sm);' }, quickCtrlRow)
		];

		var clients = Array.isArray(node.clients) ? node.clients : [];
			var rows = clients.map(function(c) {
				var sig = (c.signal !== null && c.signal !== undefined) ? (c.signal + ' dBm') : '-';
				var spd = api.formatSpeedShort(c.port_speed_mbps || c.tx_mbps || c.rx_mbps);
				var upM = Number(c.rx_mbps || 0) || '-';
				var downM = Number(c.tx_mbps || 0) || '-';
				var wifiRate = (upM !== '-' || downM !== '-') ? ('↑ ' + upM + ' / ↓ ' + downM + ' Mbps') : _('IEEE 1905.1 Report');
				var rate = (c.conn_type === 'wired') ?
					(spd ? ((_('Wired Direct') + ' ') + spd) : _('Wired Access')) :
					((c.conn_type === 'lan') ?
						_('Shared Port (rate/medium unknown)') : wifiRate);
				var hostCell = E('span', { 'style': 'display:inline-flex;align-items:center;gap:4px;' }, [
					E('span', {}, [ String(c.alias || c.hostname || c.ip || c.mac || '-') ])
				]);
				api.decorateOUI(hostCell, c.mac, false);
				return E('tr', {}, [
					E('td', {}, hostCell),
					E('td', { 'style': 'font-family:var(--zmesh-mono);font-size:12px;' }, [
						E('div', {}, [ String(c.ip || '-') ]),
						E('div', { 'style': 'color:var(--zmesh-muted);' }, [ String(c.mac || '-') ])
					]),
					E('td', {}, E('div', { 'style': 'display:flex;gap:4px;flex-wrap:wrap;' }, api.renderClientBandPills(c))),
					E('td', {}, [ sig ]),
					E('td', {}, [ rate ]),
					E('td', {}, c.mac ? E('button', {
						'type': 'button',
						'class': 'btn zmesh-btn zmesh-btn-sm',
						'click': function() {
							api.openClientActionModal(c, node, allNodes || [], function() {
								if (container)
									self.refresh(container);
							}, function() {
								self.showNodeDetailModal(node, container, allNodes);
							});
						}
					}, _('Manage')) : '')
				]);
			});

			blocks.push(E('div', { 'class': 'zmesh-table-wrap' }, [
				E('table', { 'class': 'zmesh-table' }, [
					E('thead', {}, E('tr', {}, [
						E('th', {}, _('Client Name')),
						E('th', {}, 'IP / MAC'),
						E('th', {}, _('Band / Ethernet Port')),
						E('th', {}, _('Signal Strength')),
						E('th', {}, _('Link Rate')),
						E('th', {}, _('Action'))
					])),
					E('tbody', {}, rows.length ? rows : [
						E('tr', {}, E('td', { 'colspan': 6, 'style': 'text-align:center;padding:16px;' }, _('No clients currently associated with this node')))
					])
				])
			]));

		var isOemStock = api.isOemStockProto(node.proto);
		var isTpStockRe = (node.role === 'agent' && node.proto === 'tplink-easymesh');
		var isRemovable = (node.role === 'agent' && !node.is_fttr_onu);
		var nodeUrl = (node.role === 'agent' && !isTpStockRe) ? api.formatHostUrl(node.ip, isOemStock ? '/' : '/cgi-bin/luci/') : '';
		var delBtn = isRemovable ? E('button', {
			'type': 'button',
			'class': 'btn cbi-button-negative zmesh-btn zmesh-btn-danger',
			'click': function() {
				var disp = node.alias || node.hostname || node.node_id;
				var isOn = (node.online !== false);
				var tip = isOn ?
					(_('Confirm removing node [') + disp + _('] and its pairing whitelist/alias records? Note: Removing it will clear its button-free renewal entry and disconnect its wireless backhaul.')) :
					(_('Confirm removing offline node [') + disp + _('] and its pairing whitelist/alias records?'));
				api.confirmModal(
					_('Confirm Node Removal'),
					tip,
					_('Delete Node'),
					function() {
						return api.meshAction({
							cmd: 'remove_node',
							node_id: node.node_id
						}).then(function(r) {
							if (r && r.ok === false)
								return r;
							ui.addTimeLimitedNotification(null, E('p', {}, [ (_('Removed node:') + ' ') + disp ]), 3000, 'notice');
							if (container)
								self.refresh(container);
							return r;
						});
					},
					function() {
						self.showNodeDetailModal(node, container, allNodes);
					}
				);
			}
		}, _('Delete Node')) : '';
		var fpToggleBtn = '';
		var fpOv = (floorplan.getLayoutMode() === 'floorplan' && typeof api.getFloorplanOverflowInfo === 'function') ?
			api.getFloorplanOverflowInfo(floorplan.getActivePlan().id, allNodes || [], node) : null;
		if (fpOv && fpOv.hasOverflow) {
			var fpPlanId = floorplan.getActivePlan().id;
			var fpExp = fpOv.expanded;
			var fpLbl = fpExp ?
				api.fpText('Collapse Floor Plan Clients (%d)', '收起户型图终端（%d）').format(clients.length) :
				api.fpText('Expand All Floor Plan Clients (%d)', '展开户型图全部终端（%d）').format(clients.length);
			fpToggleBtn = E('button', {
				'type': 'button',
				'class': 'btn zmesh-btn zmesh-fp-modal-toggle',
				'click': function() {
					api.setFloorplanClientsExpanded(fpPlanId, node, !fpExp);
					ui.hideModal();
					if (container) {
						if (self.lastDashboard)
							self.mountContent(container, self.lastDashboard);
						else
							self.refresh(container);
					}
				}
			}, [ fpLbl ]);
		}
		var footerRow = E('div', { 'class': 'button-row', 'style': 'margin-top:14px;display:flex;justify-content:flex-end;align-items:center;gap:8px;flex-wrap:wrap;' }, [
			fpToggleBtn,
			E('button', { 'type': 'button', 'class': 'btn cbi-button cbi-button-neutral zmesh-btn', 'click': ui.hideModal }, _('Off')),
			isTpStockRe ? E('span', { 'class': 'zmesh-pill muted', 'title': _('Stock firmware on this model disables its standalone Web UI once joined; settings are managed by the controller') }, _('Standalone Web UI Unavailable')) : '',
			nodeUrl ? E('a', { 'class': 'btn zmesh-btn', 'href': nodeUrl, 'target': '_blank', 'rel': 'noopener' }, [ _('Open Node Web UI (') + node.ip + ')' ]) : '',
			delBtn
		]);

		ui.showModal([ (_('Node Details —') + ' ') + (node.alias || node.hostname || node.node_id) ], [
			E('div', { 'class': 'zmesh-modal' }, [
				E('div', { 'class': 'zmesh-node-detail-scroll' }, blocks),
				footerRow
			])
		], 'cbi-modal', 'zmesh-node-detail-modal');
	},

	triggerWpsPair: function(container, preferRole) {
		var self = this;
		var pref = preferRole || 'auto';
		if (self.busy)
			return;
		self.busy = true;
		api.meshAction({ cmd: 'wps_press', seconds: 120, prefer_role: pref }).then(function(r) {
			self.busy = false;
			if (r && r.ok === false) {
				ui.addTimeLimitedNotification(null, E('p', {}, [ String(r.error || _('Unable to open pairing window')) ]), 4000, 'danger');
				return;
			}
			var isSub = (r && r.pair_mode === 'agent_onboard') || pref === 'agent';
			var msg = isSub ?
				_('Agent pairing window opened (120s). Press the WPS / Mesh button on the controller, or start pairing from the controller Web UI.') :
				_('Pairing window opened (120s): press the Mesh or WPS button on the agent node, or connect it directly to a LAN port via Ethernet.');
			ui.addTimeLimitedNotification(null, E('p', {}, [ msg ]), 4500, 'notice');
			self.refresh(container);
		}).catch(function() {
			self.busy = false;
		});
	},

	renderPairPanel: function(d, pairRem, container) {
		var self = this;
		if (d.pair_mode === 'agent_onboard') {
			return E('div', { 'class': 'zmesh-banner zmesh-banner-ok' }, [
				E('div', {}, [
					E('strong', {}, _('Searching for upstream controller (')),
					E('strong', { 'id': 'zmesh-wps-rem', 'style': 'font-family:var(--zmesh-mono);' }, [ String(pairRem) ]),
					E('strong', {}, _('s remaining)')),
					E('div', { 'style': 'margin-top:3px;opacity:0.9;' },
						_('Searching for a controller on the LAN. Once paired, this device will switch to DHCP client mode (automatically reverts if unreachable within 60s).'))
				]),
				E('button', {
					'type': 'button',
					'class': 'zmesh-btn',
					'click': function() {
						api.meshAction({ cmd: 'stop_pair' }).then(function() { self.refresh(container); });
					}
				}, _('Close Pairing Window Early'))
			]);
		}

		var prog = Array.isArray(d.pair_progress) ? d.pair_progress : [];
		var maxStep = 1;
		prog.forEach(function(item) {
			var st = Number(item.step || 0);
			if (st > maxStep)
				maxStep = st;
		});

		var stepCls = function(idx) {
			if (maxStep > idx || (idx === 3 && maxStep >= 3))
				return 'zmesh-step zmesh-step-done';
			if (maxStep === idx)
				return 'zmesh-step zmesh-step-active';
			return 'zmesh-step';
		};

		var recentLogs = prog.slice(-4).reverse();

		return E('div', { 'class': 'zmesh-pair-panel' }, [
			E('div', { 'style': 'display:flex;justify-content:space-between;align-items:center;flex-wrap:wrap;gap:8px;' }, [
				E('div', { 'style': 'display:flex;align-items:center;gap:8px;flex-wrap:wrap;' }, [
					E('strong', { 'style': 'font-size:14px;color:var(--zmesh-ok);' }, [
						_('Device pairing window active ('),
						E('span', { 'id': 'zmesh-wps-rem', 'style': 'font-family:var(--zmesh-mono);' }, [ String(pairRem) ]),
						_('s remaining)')
					]),
					api.pill('ok', 'EasyMesh / WPS'),
					api.pill('cyan', _('Neighbor Discovery Ready'))
				]),
				E('button', {
					'type': 'button',
					'class': 'zmesh-btn zmesh-btn-sm',
					'click': function() {
						api.meshAction({ cmd: 'stop_pair' }).then(function() { self.refresh(container); });
					}
				}, _('Close Pairing Window'))
			]),
			E('div', { 'class': 'zmesh-stepper' }, [
				E('div', { 'class': stepCls(1) }, _('1. Discover Candidate Node')),
				E('div', { 'class': stepCls(2) }, _('2. Dispatch Wireless & Backhaul Config')),
				E('div', { 'class': stepCls(3) }, _('3. Agent Online & Topology Synced'))
			]),
			E('div', { 'class': 'zmesh-guide-grid' }, [
				E('div', { 'class': 'zmesh-guide-item' }, [
					E('strong', {}, _('TP-Link Mesh+ Node')),
					E('div', { 'class': 'zmesh-sub' }, _('Briefly press the Mesh button on the device, or reset it and connect via Ethernet to a controller LAN port.'))
				]),
				E('div', { 'class': 'zmesh-guide-item' }, [
					E('strong', {}, _('Third-party Wired AP / Router')),
					E('div', { 'class': 'zmesh-sub' }, _('Set the device to Wired AP mode with the same Wi-Fi SSID and passphrase, then click “Adopt to Topology” in the discovered list below.'))
				]),
				E('div', { 'class': 'zmesh-guide-item' }, [
					E('strong', {}, _('ZTE Mesh Node')),
					E('div', { 'class': 'zmesh-sub' }, _('Power on and connect via Ethernet to a LAN port, or hold the Mesh / WPS button for ~2s to pair.'))
				]),
				E('div', { 'class': 'zmesh-guide-item' }, [
					E('strong', {}, _('ZMesh / OpenWrt Node')),
					E('div', { 'class': 'zmesh-sub' }, _('Connect to a controller LAN port via Ethernet for automatic onboarding, or hold the WPS button for ~2s to pair wirelessly.'))
				])
			]),
			recentLogs.length ? E('div', { 'class': 'zmesh-progress-log' },
				recentLogs.map(function(ev) {
					var tone = ev.step >= 3 ? 'ok' : (ev.step < 0 ? 'warn' : 'accent');
					return E('div', { 'style': 'display:flex;align-items:center;gap:7px;flex-wrap:wrap;' }, [
						api.pill(tone, ev.brand || 'Mesh'),
						E('span', {}, [ String(ev.msg || ev.stage || '-') ]),
						ev.mac ? E('span', { 'style': 'font-family:var(--zmesh-mono);color:var(--zmesh-muted);' }, [ '(' + ev.mac + ')' ]) : ''
					]);
				})
			) : ''
		]);
	},

	renderGlobalClientsCard: function(d, container) {
		var self = this;
		var nodes = Array.isArray(d.nodes) ? d.nodes : [];
		var allItems = [];
		var cnt5g = 0, cnt2g = 0, cntWired = 0, cntGuestIot = 0;

		nodes.forEach(function(n) {
			var clis = Array.isArray(n.clients) ? n.clients : [];
			clis.forEach(function(c) {
				var isWired = (c.conn_type === 'wired' || c.conn_type === 'lan');
				var isGuestIot = (c.vap_role === 'guest' || c.vap_role === 'iot');
				var is2g = (!isWired && c.band === '2.4G');
				var is5gMlo = (!isWired && !is2g && !!c.band);
				if (isWired)
					cntWired++;
				else if (is2g)
					cnt2g++;
				else if (is5gMlo)
					cnt5g++;
				if (isGuestIot)
					cntGuestIot++;
				allItems.push({
					client: c,
					node: n,
					isWired: isWired,
					is2g: is2g,
					is5gMlo: is5gMlo,
					isGuestIot: isGuestIot
				});
			});
		});

		function filterItems(curFilter) {
			return allItems.filter(function(item) {
				if (curFilter === '5g')
					return item.is5gMlo;
				if (curFilter === '2g')
					return item.is2g;
				if (curFilter === 'wired')
					return item.isWired;
				if (curFilter === 'guest_iot')
					return item.isGuestIot;
				return true;
			});
		}
		var curFilter = self.clientFilter || 'all';

		var tabs = [
			{ id: 'all', label: _('All (') + allItems.length + ')' },
			{ id: '5g', label: '5G · MLO (' + cnt5g + ')' },
			{ id: '2g', label: '2.4G (' + cnt2g + ')' },
			{ id: 'wired', label: _('Wired / LAN (') + cntWired + ')' },
			{ id: 'guest_iot', label: _('Guest · IoT (') + cntGuestIot + ')' }
		];

		var tbodyEl = null;
		var tabBar = E('div', { 'class': 'zmesh-filter-tabs' }, tabs.map(function(t) {
			return E('button', {
				'type': 'button',
				'class': 'zmesh-filter-tab' + (curFilter === t.id ? ' is-active' : ''),
				'data-filter': t.id,
				'aria-pressed': curFilter === t.id ? 'true' : 'false',
				'click': function() {
					if (self.clientFilter === t.id)
						return;
					self.clientFilter = t.id;
					/* Patch only the table body and tab state, never the topology SVG. */
					Array.prototype.forEach.call(tabBar.querySelectorAll('.zmesh-filter-tab'), function(btn) {
						var on = btn.getAttribute('data-filter') === t.id;
						btn.classList.toggle('is-active', on);
						btn.setAttribute('aria-pressed', on ? 'true' : 'false');
					});
					if (tbodyEl)
						dom.content(tbodyEl, buildClientRows(t.id));
				}
			}, [ t.label ]);
		}));

		function buildClientRows(curFilter) {
			var filtered = filterItems(curFilter);
			return filtered.length ? filtered.map(buildClientRow) : [
				E('tr', {}, E('td', { 'colspan': 6, 'style': 'text-align:center;padding:18px;color:var(--zmesh-muted);' },
					[ allItems.length ? _('No clients match the current filter') : _('No online clients across the mesh') ]))
			];
		}

		function buildClientRow(item) {
			var c = item.client;
			var n = item.node;
			var hostCell = E('span', { 'style': 'display:inline-flex;align-items:center;gap:5px;font-weight:600;' }, [
				E('span', {}, [ String(c.alias || c.hostname || c.ip || c.mac || '-') ])
			]);
			api.decorateOUI(hostCell, c.mac, false);
			var sig = (c.signal !== null && c.signal !== undefined) ? (c.signal + ' dBm') : '-';
			var spd = api.formatSpeedShort(c.port_speed_mbps || c.tx_mbps || c.rx_mbps);
			var upM = Number(c.rx_mbps || 0) || '-';
			var downM = Number(c.tx_mbps || 0) || '-';
			var wifiRateTxt = (upM !== '-' || downM !== '-') ? ('↑ ' + upM + ' / ↓ ' + downM + ' Mbps') : '-';
			var rateTxt = (c.conn_type === 'wired') ?
				(spd ? ((_('Wired Direct') + ' ') + spd) : _('Wired Direct')) :
				((c.conn_type === 'lan') ?
					_('Shared Port Access') : wifiRateTxt);
			return E('tr', {}, [
				E('td', {}, hostCell),
				E('td', { 'style': 'font-family:var(--zmesh-mono);font-size:12px;' }, [
					E('div', {}, [ String(c.ip || '-') ]),
					E('div', { 'style': 'color:var(--zmesh-muted);' }, [ String(c.mac || '-') ])
				]),
				E('td', {}, E('a', {
					'href': '#',
					'style': 'color:var(--zmesh-accent);text-decoration:none;font-weight:600;',
					'click': function(ev) {
						ev.preventDefault();
						self.showNodeDetailModal(n, container, nodes);
					}
				}, [ String(n.alias || n.hostname || n.node_id) ])),
				E('td', {}, E('div', { 'style': 'display:flex;gap:4px;flex-wrap:wrap;' }, api.renderClientBandPills(c))),
				E('td', { 'style': 'font-family:var(--zmesh-mono);font-size:12px;' }, [
					E('div', {}, [ sig !== '-' ? ((_('Signal') + ' ') + sig) : rateTxt ]),
					sig !== '-' && rateTxt !== '-' ? E('div', { 'style': 'color:var(--zmesh-muted);' }, [ rateTxt ]) : ''
				]),
				E('td', {}, c.mac ? E('button', {
					'type': 'button',
					'class': 'btn zmesh-btn zmesh-btn-sm',
					'click': function() {
						api.openClientActionModal(c, n, nodes, function() {
							self.refresh(container);
						});
					}
				}, _('Manage')) : '')
			]);
		}

		var rows = buildClientRows(curFilter);
		tbodyEl = E('tbody', {}, rows);

		return E('div', { 'class': 'zmesh-card' }, [
			E('div', { 'class': 'zmesh-head' }, [
				E('div', {}, [
					E('h3', { 'class': 'zmesh-title' }, _('Mesh-wide online clients and real-time 2.4G / 5G / Wired distribution')),
					E('div', { 'class': 'zmesh-sub' }, _('Three-layer attribution using controller/agent wireless association tables, TP-Link Mesh+ / ZTE 1905 reports, and non-uplink port FDB; supports custom aliases, 802.11v roaming steering, and mesh-wide Wi-Fi blocking'))
				]),
				tabBar
			]),
			E('div', { 'class': 'zmesh-table-wrap' }, [
				E('table', { 'class': 'zmesh-table' }, [
					E('thead', {}, E('tr', {}, [
						E('th', {}, _('Client Name')),
						E('th', {}, 'IP / MAC'),
						E('th', {}, _('Attached Node')),
						E('th', {}, _('Band / Physical Port')),
						E('th', {}, _('Signal / Link Rate')),
						E('th', {}, _('Action'))
					])),
					tbodyEl
				])
			])
		]);
	},

	openFloorplanPicker: function(container, data) {
		var self = this;
		var activeId = floorplan.getPlanId();
		var templates = floorplan.listTemplates();
		var categories = floorplan.listTemplateCategories ? floorplan.listTemplateCategories() : [];
		var catById = {};
		categories.forEach(function(c) { catById[c.id] = c; });
		var custom = floorplan.getCustomPlan();
		var statusEl = E('div', { 'class': 'zmesh-fp-upload-status' });
		var fileInput = E('input', {
			'type': 'file',
			'accept': 'image/png,image/jpeg,image/webp,image/gif',
			'class': 'zmesh-fp-file',
			'style': 'display:none;'
		});
		var uploadBusy = false;

		function applyPlan(id, clearPos) {
			floorplan.setPlanId(id);
			if (clearPos)
				floorplan.clearDevicePositions(id);
			floorplan.setLayoutMode('floorplan');
			ui.hideModal();
			self.mountContent(container, data);
		}

		function categoryLabel(tpl) {
			var cat = tpl && catById[tpl.category];
			return cat ? _(cat.label) : '';
		}

		var PAGE_SIZE = 8;
		var filterState = { category: 'all', query: '', sort: 'default', limit: PAGE_SIZE };

		function matchesFilter(tpl) {
			if (filterState.category !== 'all' && tpl.category !== filterState.category)
				return false;
			if (!filterState.query)
				return true;
			var tags = Array.isArray(tpl.tags) ? tpl.tags.join(' ') : String(tpl.tags || '');
			var hay = [ _(tpl.name), _(tpl.subtitle), tags, String(tpl.area || '') ].join(' ').toLowerCase();
			return hay.indexOf(filterState.query) >= 0;
		}

		function buildCard(tpl) {
			var active = (activeId === tpl.id);
			var catLbl = categoryLabel(tpl);
			var badgeTxt = Math.round(tpl.area) + ' m²';
			if (tpl.plotArea)
				badgeTxt += ' · ' + _('Plot') + ' ' + Math.round(tpl.plotArea) + ' m²';
			return E('button', {
				'type': 'button',
				'class': 'zmesh-fp-card' + (active ? ' is-active' : ''),
				'data-plan-id': tpl.id,
				'aria-pressed': active ? 'true' : 'false',
				'click': function() { applyPlan(tpl.id, false); }
			}, [
				catLbl ? E('span', { 'class': 'zmesh-fp-card-cat' }, [ catLbl ]) : '',
				E('div', { 'class': 'zmesh-fp-card-preview' }, [ floorplan.buildPreviewForId(tpl.id) ]),
				E('div', { 'class': 'zmesh-fp-card-meta' }, [
					E('div', { 'class': 'zmesh-fp-card-name' }, [ _(tpl.name) ]),
					E('div', { 'class': 'zmesh-fp-card-sub' }, [ _(tpl.subtitle) ])
				]),
				E('div', { 'class': 'zmesh-fp-card-badge' }, [ badgeTxt ])
			]);
		}

		var tplTabs = [ { id: 'all', label: _('All categories') } ].concat(categories.map(function(c) {
			return { id: c.id, label: _(c.label) };
		}));
		var tabBar = E('div', { 'class': 'zmesh-fp-tpl-tabs zmesh-filter-tabs' }, tplTabs.map(function(c) {
			var on = (filterState.category === c.id);
			return E('button', {
				'type': 'button',
				'class': 'zmesh-fp-tpl-tab zmesh-filter-tab' + (on ? ' is-active' : ''),
				'data-category': c.id,
				'aria-pressed': on ? 'true' : 'false',
				'click': function() {
					filterState.category = c.id;
					filterState.limit = PAGE_SIZE;
					Array.prototype.forEach.call(tabBar.querySelectorAll('.zmesh-fp-tpl-tab'), function(btn) {
						var activeTab = btn.getAttribute('data-category') === c.id;
						btn.classList.toggle('is-active', activeTab);
						btn.setAttribute('aria-pressed', activeTab ? 'true' : 'false');
					});
					renderCards();
				}
			}, [ c.label ]);
		}));

		var searchInput = E('input', {
			'type': 'search',
			'class': 'zmesh-fp-tpl-search zmesh-input',
			'placeholder': _('Search templates'),
			'aria-label': _('Search templates')
		});
		var sortSelect = E('select', {
			'class': 'zmesh-fp-tpl-sort zmesh-input',
			'aria-label': _('Sort by area')
		}, [
			E('option', { 'value': 'default' }, [ _('Default') ]),
			E('option', { 'value': 'asc' }, [ _('Sort by area') + ' ↑' ]),
			E('option', { 'value': 'desc' }, [ _('Sort by area') + ' ↓' ])
		]);

		var filterBar = E('div', { 'class': 'zmesh-fp-tpl-filters' }, [ tabBar, searchInput, sortSelect ]);
		var gridEl = E('div', { 'class': 'zmesh-fp-grid zmesh-fp-tpl-grid' });
		var moreBtn = E('button', {
			'type': 'button',
			'class': 'zmesh-btn zmesh-fp-tpl-more',
			'click': function() {
				filterState.limit += PAGE_SIZE;
				renderCards();
			}
		}, _('Show more'));
		var selHint = E('div', { 'class': 'zmesh-fp-tpl-selected', 'style': 'font-size:11px;color:var(--zmesh-muted);margin-top:4px;' });

		function renderCards() {
			var filtered = templates.filter(matchesFilter);
			if (filterState.sort === 'asc')
				filtered.sort(function(a, b) { return a.area - b.area; });
			else if (filterState.sort === 'desc')
				filtered.sort(function(a, b) { return b.area - a.area; });

			var batch = filtered.slice(0, filterState.limit);
			if (batch.length && filtered.length > filterState.limit && !batch.some(function(t) { return t.id === activeId; })) {
				var activeTpl = filtered.filter(function(t) { return t.id === activeId; })[0];
				if (activeTpl)
					batch[batch.length - 1] = activeTpl;
			}
			dom.content(gridEl, batch.map(buildCard));
			moreBtn.style.display = (filtered.length > filterState.limit) ? '' : 'none';

			var curTpl = templates.filter(function(t) { return t.id === activeId; })[0];
			selHint.textContent = curTpl ? ('✓ ' + _(curTpl.name)) : ((activeId === 'custom' && custom) ? ('✓ ' + custom.name) : '');
			selHint.style.display = selHint.textContent ? '' : 'none';
		}

		searchInput.addEventListener('input', function() {
			filterState.query = String(searchInput.value || '').trim().toLowerCase();
			filterState.limit = PAGE_SIZE;
			renderCards();
		});
		sortSelect.addEventListener('change', function() {
			filterState.sort = sortSelect.value;
			filterState.limit = PAGE_SIZE;
			renderCards();
		});

		var uploadTile = E('button', {
			'type': 'button',
			'class': 'zmesh-fp-card zmesh-fp-upload-card',
			'id': 'zmesh-fp-upload-btn',
			'click': function() {
				if (!uploadBusy)
					fileInput.click();
			}
		}, [
			E('div', { 'class': 'zmesh-fp-upload-plus' }, [ '+' ]),
			E('div', { 'class': 'zmesh-fp-card-name' }, [ custom ? _('Replace Custom Image') : _('Upload Custom Floor Plan') ]),
			E('div', { 'class': 'zmesh-fp-card-sub' }, [ _('PNG / JPEG / WebP · saved on this router') ])
		]);

		fileInput.addEventListener('change', function() {
			var f = fileInput.files && fileInput.files[0];
			if (!f || uploadBusy)
				return;
			uploadBusy = true;
			statusEl.textContent = _('Processing image...');
			statusEl.className = 'zmesh-fp-upload-status';
			floorplan.importImageFile(f).then(function(res) {
				floorplan.saveCustomPlan(res.dataUrl, res.name, res.width, res.height);
				uploadBusy = false;
				applyPlan('custom', false);
			}).catch(function(err) {
				uploadBusy = false;
				statusEl.textContent = api.safeErrorText(err, _('Failed to import the selected image.'));
				statusEl.className = 'zmesh-fp-upload-status is-error';
				fileInput.value = '';
			});
		});

		var customCards = [];
		if (custom) {
			var activeCustom = (activeId === 'custom');
			customCards.push(E('button', {
				'type': 'button',
				'class': 'zmesh-fp-card' + (activeCustom ? ' is-active' : ''),
				'data-plan-id': 'custom',
				'aria-pressed': activeCustom ? 'true' : 'false',
				'click': function() { applyPlan('custom', false); }
			}, [
				E('div', { 'class': 'zmesh-fp-card-preview' }, [ floorplan.buildPreviewForId('custom') ]),
				E('div', { 'class': 'zmesh-fp-card-meta' }, [
					E('div', { 'class': 'zmesh-fp-card-name' }, [ custom.name ]),
					E('div', { 'class': 'zmesh-fp-card-sub' }, [ _('Custom image · saved on this router') ])
				])
			]));
		}

		var removeBtn = custom ? E('button', {
			'type': 'button',
			'class': 'zmesh-btn zmesh-btn-sm zmesh-fp-remove-custom',
			'click': function() {
				floorplan.clearCustomPlan();
				ui.hideModal();
				self.mountContent(container, data);
			}
		}, _('Remove Custom Image')) : '';

		var importInput = E('input', {
			'type': 'file',
			'accept': '.json,application/json',
			'class': 'zmesh-fp-file',
			'style': 'display:none;'
		});
		var exportBtn = E('button', {
			'type': 'button',
			'class': 'zmesh-btn zmesh-btn-sm zmesh-fp-export-btn',
			'title': _('Save the custom floor plan, rooms and device positions to a file'),
			'click': function() {
				try {
					var cfg = floorplan.exportState();
					var txt = JSON.stringify(cfg, null, 2);
					var url = URL.createObjectURL(new Blob([ txt ], { 'type': 'application/json;charset=utf-8' }));
					var a = document.createElement('a');
					a.href = url;
					a.download = 'zmesh-floorplan-' + String(cfg.planId).replace(/[^A-Za-z0-9_-]/g, '') + '.json';
					document.body.appendChild(a);
					a.click();
					document.body.removeChild(a);
					window.setTimeout(function() { URL.revokeObjectURL(url); }, 1000);
					statusEl.textContent = _('Floor plan configuration exported.');
					statusEl.className = 'zmesh-fp-upload-status';
				} catch (err) {
					statusEl.textContent = api.safeErrorText(err, _('Failed to export the floor plan configuration.'));
					statusEl.className = 'zmesh-fp-upload-status is-error';
				}
			}
		}, _('Export Configuration'));
		var importBtn = E('button', {
			'type': 'button',
			'class': 'zmesh-btn zmesh-btn-sm zmesh-fp-import-btn',
			'title': _('Restore a previously exported floor plan configuration'),
			'click': function() { importInput.click(); }
		}, _('Import Configuration'));

		importInput.addEventListener('change', function() {
			var f = importInput.files && importInput.files[0];
			if (!f)
				return;
			if (f.size > 1048576) {
				statusEl.textContent = _('The selected configuration file is too large.');
				statusEl.className = 'zmesh-fp-upload-status is-error';
				importInput.value = '';
				return;
			}
			var reader = new FileReader();
			reader.onerror = function() {
				statusEl.textContent = _('Unable to read the selected configuration file.');
				statusEl.className = 'zmesh-fp-upload-status is-error';
				importInput.value = '';
			};
			reader.onload = function() {
				try {
					var obj = JSON.parse(String(reader.result || ''));
					var res = floorplan.importState(obj);
					var preferenceSaved = floorplan.setCoverageEnabled(!!res.coverage);
					ui.hideModal();
					self.mountContent(container, data);
					if (preferenceSaved)
						ui.addTimeLimitedNotification(null, E('p', {}, _('Floor plan configuration imported.')), 3000, 'notice');
					else
						ui.addTimeLimitedNotification(null, E('p', {}, _('Unable to save coverage map preference.')), 4000, 'warning');
				} catch (err) {
					statusEl.textContent = api.safeErrorText(err, _('Failed to import the selected configuration.'));
					statusEl.className = 'zmesh-fp-upload-status is-error';
				}
				importInput.value = '';
			};
			reader.readAsText(f);
		});

		var body = E('div', { 'class': 'zmesh-modal zmesh-fp-picker' }, [
			E('div', { 'class': 'zmesh-fp-picker-head' }, [
				E('div', { 'class': 'zmesh-fp-picker-title' }, _('Built-in Floor Plans')),
				E('div', { 'class': 'zmesh-sub' }, _('Original templates drawn by ZMesh. Click a plan to apply it and place devices into rooms automatically; drag devices afterwards to fine-tune.')),
				selHint
			]),
			filterBar,
			gridEl,
			moreBtn,
			E('div', { 'class': 'zmesh-fp-picker-head', 'style': 'margin-top:18px;' }, [
				E('div', { 'class': 'zmesh-fp-picker-title' }, _('Custom Floor Plan')),
				E('div', { 'class': 'zmesh-sub' }, [ _('Upload your own floor plan image. It is resized in this browser and saved in this router configuration (shared with ZMesh admins), never uploaded to external servers. Please make sure you have the right to use the image.') ])
			]),
			E('div', { 'class': 'zmesh-fp-grid zmesh-fp-grid-custom' }, [ uploadTile ].concat(customCards)),
			fileInput,
			importInput,
			statusEl,
			E('div', { 'class': 'zmesh-fp-picker-foot' }, [
				E('div', { 'class': 'zmesh-fp-picker-foot-left' }, [ removeBtn, exportBtn, importBtn ]),
				E('button', { 'type': 'button', 'class': 'zmesh-btn', 'click': ui.hideModal }, _('Close'))
			])
		]);
		renderCards();
		ui.showModal([ _('Choose Floor Plan') ], [ body ], 'cbi-modal', 'zmesh-fp-picker-modal');
	},

	openFloorSettingsModal: function(container, data) {
		var self = this;
		var st = floorplan.listFloors();
		var draftItems = st.items.map(function(it) { return Object.assign({}, it); });
		var draftActive = st.active;
		var templates = floorplan.listTemplates();
		var slabOpts = floorplan.listSlabOptions();
		var rowsHost = E('div', { 'class': 'zmesh-fp-floor-rows' });

		function cleanLabel(v, fallback) {
			var s = String(v == null ? '' : v).replace(/[\u0000-\u001f\u007f\u200b-\u200f]/g, '').trim().slice(0, 16);
			return s || fallback;
		}

		function collectDraft() {
			var rows = rowsHost.querySelectorAll('.zmesh-fp-floor-rowitem');
			var out = [];
			var activeIdx = 0;
			Array.prototype.forEach.call(rows, function(el, i) {
				var nameEl = el.querySelector('[data-f="name"]');
				var hEl = el.querySelector('[data-f="h"]');
				var slabEl = el.querySelector('[data-f="slab"]');
				var planEl = el.querySelector('[data-f="plan"]');
				var actEl = el.querySelector('[data-f="active"]');
				out.push({
					id: (draftItems[i] && draftItems[i].id) || ('flr-draft-' + (i + 1)),
					name: cleanLabel(nameEl ? nameEl.value : '', (i + 1) + 'F'),
					heightM: hEl ? parseFloat(hEl.value) : 3,
					slab: slabEl ? slabEl.value : 'concrete',
					planId: planEl ? planEl.value : (draftItems[i] ? draftItems[i].planId : 'fourbed')
				});
				if (actEl && actEl.checked)
					activeIdx = i;
			});
			if (!out.length)
				return { items: draftItems, active: draftActive };
			return { items: out, active: activeIdx };
		}

		function makePlanSelect(currentPlan) {
			var sel = E('select', { 'data-f': 'plan', 'class': 'zmesh-input zmesh-fp-mini-input' });
			var categories = floorplan.listTemplateCategories ? floorplan.listTemplateCategories() : [];
			var byCat = {};
			var uncategorized = [];
			templates.forEach(function(t) {
				if (t.category)
					(byCat[t.category] = byCat[t.category] || []).push(t);
				else
					uncategorized.push(t);
			});
			function appendOption(parent, t) {
				var opt = E('option', { 'value': t.id }, [ _(t.name || t.id) ]);
				if (t.id === currentPlan) opt.selected = true;
				parent.appendChild(opt);
			}
			categories.forEach(function(cat) {
				var list = byCat[cat.id] || [];
				delete byCat[cat.id];
				if (!list.length)
					return;
				var grp = E('optgroup', { 'label': _(cat.label) });
				list.forEach(function(t) { appendOption(grp, t); });
				sel.appendChild(grp);
			});
			Object.keys(byCat).forEach(function(key) {
				var grp = E('optgroup', { 'label': _(key) });
				byCat[key].forEach(function(t) { appendOption(grp, t); });
				sel.appendChild(grp);
			});
			uncategorized.forEach(function(t) { appendOption(sel, t); });
			var cp = floorplan.getCustomPlan ? floorplan.getCustomPlan() : null;
			if (cp) {
				var co = E('option', { 'value': 'custom' }, [ _('Custom Floor Plan') ]);
				if (currentPlan === 'custom') co.selected = true;
				sel.appendChild(co);
			}
			return sel;
		}

		function renderRows() {
			rowsHost.textContent = '';
			var countEl = document.querySelector('.zmesh-fp-count-input');
			if (countEl) countEl.value = String(draftItems.length);
			draftItems.forEach(function(fl, i) {
				var nameIn = E('input', { 'type': 'text', 'maxlength': '16', 'data-f': 'name', 'class': 'zmesh-input zmesh-fp-mini-input', 'value': fl.name, 'aria-label': _('Floor Name') });
				var hIn = E('input', { 'type': 'number', 'step': '0.1', 'min': '2.2', 'max': '6', 'data-f': 'h', 'class': 'zmesh-input zmesh-fp-mini-input', 'value': String(fl.heightM), 'aria-label': _('Floor height') });
				var slabSel = E('select', { 'data-f': 'slab', 'class': 'zmesh-input zmesh-fp-mini-input', 'aria-label': _('Floor Slab') });
				slabOpts.forEach(function(o2) {
					var opt = E('option', { 'value': o2.key }, [ slabLabel(o2.key, o2.attenDb) ]);
					if (o2.key === fl.slab) opt.selected = true;
					slabSel.appendChild(opt);
				});
				var planSel = makePlanSelect(fl.planId);
				var radio = E('input', { 'type': 'radio', 'name': 'zmesh-fp-active-floor', 'data-f': 'active' });
				if (i === draftActive) radio.checked = true;
				var delBtn = E('button', {
					'type': 'button', 'class': 'zmesh-btn zmesh-btn-sm zmesh-fp-del-row',
					'disabled': draftItems.length <= 1 ? 'disabled' : null,
					'click': function() {
						if (draftItems.length <= 1) return;
						var c = collectDraft();
						c.items.splice(i, 1);
						draftItems = c.items;
						draftActive = c.active >= draftItems.length ? draftItems.length - 1 : c.active;
						renderRows();
					}
				}, _('Delete'));
				var item = E('div', { 'class': 'zmesh-fp-floor-rowitem' }, [
					E('div', { 'class': 'zmesh-fp-floor-idx' }, [ E('label', { 'class': 'zmesh-fp-active-lbl', 'title': _('Set as current view floor') }, [ radio, E('span', {}, [ String(i + 1) + 'F' ]) ]) ]),
					E('div', { 'class': 'zmesh-fp-row-fields' }, [
						nameIn, hIn, slabSel, planSel, delBtn
					])
				]);
				rowsHost.appendChild(item);
			});
		}

		var countInput = E('input', { 'type': 'number', 'min': '1', 'max': '16', 'step': '1', 'value': String(draftItems.length), 'class': 'zmesh-input zmesh-fp-count-input', 'aria-label': _('Floor Count') });
		function resizeDraft(target, makeLastActive) {
			var c = collectDraft();
			var t = Math.round(Number(target));
			if (!isFinite(t)) t = c.items.length;
			t = Math.max(1, Math.min(16, t));
			draftItems = c.items.slice(0, t);
			while (draftItems.length < t) {
				var last = draftItems[draftItems.length - 1];
				var n = draftItems.length;
				var usedIds = draftItems.map(function(it) { return it.planId; });
				var freeTpl = templates.map(function(tpl) { return tpl.id; }).filter(function(id) { return usedIds.indexOf(id) < 0; })[0] || last.planId;
				draftItems.push({ id: 'flr-new-' + n + '-' + (Date.now() % 1000000), name: (n + 1) + 'F', heightM: last.heightM, slab: last.slab, planId: freeTpl });
			}
			if (makeLastActive)
				draftActive = draftItems.length - 1;
			else if (draftActive >= draftItems.length)
				draftActive = draftItems.length - 1;
			else
				draftActive = c.active < draftItems.length ? c.active : 0;
			renderRows();
		}
		var applyCountBtn = E('button', {
			'type': 'button', 'class': 'zmesh-btn zmesh-btn-sm',
			'click': function() { resizeDraft(countInput.value, false); }
		}, _('Apply'));

		var addBtn = E('button', {
			'type': 'button', 'class': 'zmesh-btn zmesh-btn-sm',
			'click': function() {
				if (draftItems.length >= 16) return;
				resizeDraft(draftItems.length + 1, true);
			}
		}, _('Add Floor'));

		var saveBtn = E('button', {
			'type': 'button', 'class': 'zmesh-btn zmesh-btn-primary zmesh-btn-sm',
			'click': function() {
				var c = collectDraft();
				floorplan.replaceFloors(c.items, c.active);
				ui.hideModal();
				self.mountContent(container, data);
			}
		}, _('Save All'));

		renderRows();
		var body = E('div', { 'class': 'zmesh-modal zmesh-fp-floor-modal' }, [
			E('div', { 'class': 'zmesh-fp-atten-card' }, [
				E('div', { 'class': 'zmesh-fp-count-bar' }, [
					E('span', { 'class': 'zmesh-fp-floor-lbl' }, [ _('Floor Count') ]),
					countInput,
					applyCountBtn,
					addBtn,
					E('span', { 'class': 'zmesh-sub' }, [ _('1 – 16 floors supported') ])
				]),
				E('div', { 'class': 'zmesh-sub' }, [ _('Each floor can be named and given its own height, slab material and plan template. Radio selects which floor is shown now.') ])
			]),
			E('div', { 'class': 'zmesh-fp-row-header zmesh-sub' }, [ _('Name / Height / Slab / Plan') ]),
			rowsHost,
			buildMaterialSection(),
			E('div', { 'class': 'button-row zmesh-fp-modal-foot', 'style': 'display:flex;gap:8px;justify-content:flex-end;margin-top:14px;' }, [
				E('button', { 'type': 'button', 'class': 'zmesh-btn zmesh-btn-sm', 'data-dismiss': 'modal', 'click': ui.hideModal }, [ _('Close') ]),
				saveBtn
			])
		]);
		ui.showModal([ _('Floor Settings') ], [ body ], 'cbi-modal', 'zmesh-floor-settings-modal');
	},

	openFloorplanEditor: function(container, data) {
		var self = this;
		var planId = floorplan.getPlanId();
		var draft = floorplan.getEditableRooms(planId);
		var lastEditedId = draft.length ? draft[draft.length - 1].id : null;
		var statusEl = E('div', { 'class': 'zmesh-fp-editor-status' });
		var stage = E('div', { 'class': 'zmesh-fp-editor-stage' });
		var listEl = E('div', { 'class': 'zmesh-fp-room-list' });
		var totalEl = E('div', { 'class': 'zmesh-fp-editor-total' });
		var planName = floorplan.getActivePlan().name;
		var rowRefs = {};
		var dragState = null;
		var editorIso = !!(floorplan.getView3D && floorplan.getView3D());
		var editorMerge = false;
		var calibMode = false;
		var calibPanelOpen = false;
		var calibPts = [];

		function fmt(v) {
			var n = Math.round(Number(v) * 100) / 100;
			return isFinite(n) ? String(n) : '';
		}
		function findRoom(id) {
			for (var i = 0; i < draft.length; i++) {
				if (draft[i].id === id)
					return draft[i];
			}
			return null;
		}
		function totalArea() {
			return draft.reduce(function(s, r) { return s + Number(r.mw) * Number(r.mh); }, 0);
		}
		function refreshPreview() {
			var dragging = !!(dragState && dragState.active);
			var svg = floorplan.buildEditorPreviewSvg(draft, planId, {
				skipResolve: dragging,
				transform: dragging ? dragState.tr : null,
				iso: editorIso
			});
			var flForMerge = floorplan.listFloors ? floorplan.listFloors() : { items: [], active: 0 };
			if (editorMerge && flForMerge.items.length > 1) {
				var mWrap = E('div', { 'class': 'zmesh-fp-editor-merge-wrap' });
				var mainCol = E('div', { 'class': 'zmesh-fp-editor-merge-main' });
				var curTag = E('div', { 'class': 'zmesh-fp-merge-current-tag' }, [ _('Editing floor') + ': ' + (flForMerge.items[flForMerge.active] ? flForMerge.items[flForMerge.active].name : '') ]);
				mainCol.appendChild(curTag);
				mainCol.appendChild(svg);
				mWrap.appendChild(mainCol);
				var sideCol = E('div', { 'class': 'zmesh-fp-editor-merge-side' });
				flForMerge.items.forEach(function(flObj, fi) {
					if (fi === flForMerge.active) return;
					var otherRooms = floorplan.getEditableRooms(flObj.planId);
					var miniSvg = floorplan.buildEditorPreviewSvg(otherRooms, flObj.planId, { iso: editorIso, interactive: false });
					var mt = E('div', { 'class': 'zmesh-fp-merge-mini-title' }, [ flObj.name + ' (' + _('Reference') + ')' ]);
					var cardEl = E('div', { 'class': 'zmesh-fp-editor-mini-floor' }, [ mt, miniSvg ]);
					sideCol.appendChild(cardEl);
				});
				mWrap.appendChild(sideCol);
				dom.content(stage, [ mWrap ]);
			} else {
				dom.content(stage, [ svg ]);
			}
			if (!dragging) {
				floorplan.attachEditorRoomDrag(svg, {
					stage: stage,
					onStart: function(rid) {
						var rm = findRoom(rid);
						if (!rm)
							return;
						dragState = {
							active: true,
							rid: rid,
							tr: floorplan.editableLayoutTransformForRooms(draft, planId),
							startMx: rm.mx,
							startMy: rm.my,
							moved: false
						};
					},
					onMove: function(rid, dxSvg, dySvg) {
						if (!dragState || dragState.rid !== rid)
							return;
						dragState.moved = true;
						var scale = Math.max(1, dragState.tr.scale);
						var nmx = Math.round((dragState.startMx + dxSvg / scale) * 100) / 100;
						var nmy = Math.round((dragState.startMy + dySvg / scale) * 100) / 100;
						draft = draft.map(function(r) {
							if (r.id !== rid)
								return r;
							var c = Object.assign({}, r);
							c.mx = nmx;
							c.my = nmy;
							return c;
						});
						clearStatus();
						refreshPreview();
					},
					onEnd: function(rid, moved) {
						if (dragState && dragState.moved) {
							if (moved !== false) {
								draft = floorplan.resolveDraftRooms(draft, rid);
								lastEditedId = rid;
								setStatus(_('Room moved. Save to apply.'), false);
							} else {
								var sx = dragState.startMx, sy = dragState.startMy;
								draft = draft.map(function(r) {
									if (r.id !== rid)
										return r;
									var c = Object.assign({}, r);
									c.mx = sx;
									c.my = sy;
									return c;
								});
							}
						}
						dragState = null;
						refreshPreview();
					}
				});
				/* Scale calibration mode: a plain click handler only. The
				 * .zmesh-fp-calibrating class disables room hit targets via CSS
				 * so no other click/drag handler fires while measuring. */
				if (calibMode && typeof svg.addEventListener === 'function') {
					svg.classList.add('zmesh-fp-calibrating');
					svg.addEventListener('click', onCalibClick);
				}
			}
			totalEl.textContent = (_('Rooms:') + ' ') + draft.length + ' · ' + _('Total area:') + ' ' + fmt(totalArea()) + ' m²';
		}
		function clearStatus() {
			statusEl.textContent = '';
			statusEl.className = 'zmesh-fp-editor-status';
		}
		function setStatus(msg, isErr) {
			statusEl.textContent = msg;
			statusEl.className = 'zmesh-fp-editor-status' + (isErr ? ' is-error' : '');
		}
		function syncRow(rm) {
			var refs = rowRefs[rm.id];
			if (!refs)
				return;
			refs.w.value = fmt(rm.mw);
			refs.h.value = fmt(rm.mh);
			refs.a.value = fmt(rm.mw * rm.mh);
		}

		function buildList() {
			rowRefs = {};
			listEl.textContent = '';
			draft.forEach(function(rm, idx) {
				var nameInput = E('input', {
					'type': 'text', 'class': 'zmesh-input zmesh-input-sm zmesh-fp-r-name',
					'maxlength': '40', 'value': floorplan.roomDisplayName(rm), 'placeholder': _('Room name'),
					'aria-label': _('Room name')
				});
				var wInput = E('input', {
					'type': 'number', 'class': 'zmesh-input zmesh-input-sm zmesh-fp-r-w',
					'min': '0.8', 'max': '40', 'step': '0.1', 'value': fmt(rm.mw),
					'aria-label': _('Width (m)')
				});
				var hInput = E('input', {
					'type': 'number', 'class': 'zmesh-input zmesh-input-sm zmesh-fp-r-h',
					'min': '0.8', 'max': '40', 'step': '0.1', 'value': fmt(rm.mh),
					'aria-label': _('Length (m)')
				});
				var aInput = E('input', {
					'type': 'number', 'class': 'zmesh-input zmesh-input-sm zmesh-fp-r-a',
					'min': '0.64', 'max': '1600', 'step': '0.1', 'value': fmt(rm.mw * rm.mh),
					'aria-label': _('Area (m²)')
				});
				var matSel = E('select', { 'class': 'zmesh-input zmesh-input-sm zmesh-fp-r-mat', 'aria-label': _('Wall material') });
				matSel.appendChild(E('option', { 'value': '' }, [ _('Not set') ]));
				(floorplan.listWallMaterials ? floorplan.listWallMaterials() : []).forEach(function(m) {
					var opt = E('option', { 'value': m.key }, [ wallMaterialLabel(m.key) ]);
					if (rm.wallMaterial === m.key)
						opt.selected = true;
					matSel.appendChild(opt);
				});
				var rid = rm.id;
				rowRefs[rid] = { w: wInput, h: hInput, a: aInput, name: nameInput, mat: matSel };

				nameInput.addEventListener('input', function() {
					draft = floorplan.applyRoomChange(draft, rid, { name: nameInput.value }, planId);
					lastEditedId = rid;
					clearStatus();
					refreshPreview();
				});
				function applyDim(key, input) {
					var v = parseFloat(input.value);
					if (!isFinite(v) || v <= 0)
						return;
					var patch = {};
					patch[key] = v;
					draft = floorplan.applyRoomChange(draft, rid, patch, planId);
					lastEditedId = rid;
					var cur = findRoom(rid);
					if (cur)
						syncRow(cur);
					clearStatus();
					refreshPreview();
				}
				wInput.addEventListener('input', function() { applyDim('mw', wInput); });
				hInput.addEventListener('input', function() { applyDim('mh', hInput); });
				aInput.addEventListener('input', function() {
					var v = parseFloat(aInput.value);
					if (!isFinite(v) || v <= 0)
						return;
					draft = floorplan.applyRoomChange(draft, rid, { area: v }, planId);
					lastEditedId = rid;
					var cur = findRoom(rid);
					if (cur)
						syncRow(cur);
					clearStatus();
					refreshPreview();
				});
				matSel.addEventListener('change', function() {
					draft = floorplan.applyRoomChange(draft, rid, { wallMaterial: matSel.value }, planId);
					lastEditedId = rid;
					clearStatus();
					refreshPreview();
				});
				function normalizeInput(input, field) {
					var cur = findRoom(rid);
					if (!cur)
						return;
					if (field === 'name')
						input.value = floorplan.roomDisplayName(cur);
					else if (field === 'w')
						input.value = fmt(cur.mw);
					else if (field === 'h')
						input.value = fmt(cur.mh);
					else
						input.value = fmt(cur.mw * cur.mh);
				}
				nameInput.addEventListener('blur', function() { normalizeInput(nameInput, 'name'); });
				wInput.addEventListener('blur', function() { normalizeInput(wInput, 'w'); });
				hInput.addEventListener('blur', function() { normalizeInput(hInput, 'h'); });
				aInput.addEventListener('blur', function() { normalizeInput(aInput, 'a'); });

				var delBtn = E('button', {
					'type': 'button',
					'class': 'zmesh-btn zmesh-btn-sm zmesh-fp-r-del',
					'disabled': draft.length <= 1 ? 'disabled' : null,
					'title': _('Delete room'),
					'aria-label': _('Delete room'),
					'click': function() {
						if (draft.length <= 1) {
							setStatus(_('At least one room must remain.'), true);
							return;
						}
						draft = draft.filter(function(r) { return r.id !== rid; });
						if (lastEditedId === rid)
							lastEditedId = draft.length ? draft[0].id : null;
						clearStatus();
						buildList();
						refreshPreview();
					}
				}, _('Delete'));

				listEl.appendChild(E('div', { 'class': 'zmesh-fp-room-row', 'data-room-id': rid }, [
					E('div', { 'class': 'zmesh-fp-row-head' }, [
						E('span', { 'class': 'zmesh-fp-row-idx' }, [ String(idx + 1) ]),
						nameInput,
						delBtn
					]),
					E('div', { 'class': 'zmesh-fp-row-dims' }, [
						E('label', { 'class': 'zmesh-fp-field' }, [
							E('span', {}, _('Width (m)')),
							wInput
						]),
						E('label', { 'class': 'zmesh-fp-field' }, [
							E('span', {}, _('Length (m)')),
							hInput
						]),
						E('label', { 'class': 'zmesh-fp-field' }, [
							E('span', {}, _('Area (m²)')),
							aInput
						]),
						E('label', { 'class': 'zmesh-fp-field' }, [
							E('span', {}, _('Wall material')),
							matSel
						])
					])
				]));
			});
		}

		function addRoom() {
			draft = floorplan.addDraftRoom(draft, planId);
			var added = draft[draft.length - 1];
			lastEditedId = added.id;
			setStatus(_('Room added. Edit its name and dimensions, then save.'), false);
			buildList();
			refreshPreview();
			var refs = rowRefs[added.id];
			if (refs && refs.name) {
				try {
					refs.name.focus();
					refs.name.select();
				} catch (e) {}
			}
		}

		function autoArrange() {
			draft = floorplan.autoArrangeDraftRooms(draft, planId);
			setStatus(_('Rooms arranged automatically. Save to apply.'), false);
			refreshPreview();
		}

		function save() {
			if (!draft.length) {
				setStatus(_('At least one room must remain.'), true);
				return;
			}
			try {
				var res = floorplan.saveEditableRooms(planId, draft, lastEditedId);
				if (res && res.ok === false) {
					setStatus(res.error || _('Failed to save floor plan changes.'), true);
					return;
				}
			} catch (err) {
				setStatus(api.safeErrorText(err, _('Failed to save floor plan changes.')), true);
				return;
			}
			ui.hideModal();
			self.mountContent(container, data);
			ui.addTimeLimitedNotification(null, E('p', {}, _('Floor plan rooms saved')), 3000, 'notice');
		}

		var addBtn = E('button', {
			'type': 'button',
			'class': 'zmesh-btn zmesh-btn-sm zmesh-fp-add-btn',
			'click': addRoom
		}, _('Add Room'));
		var arrangeBtn = E('button', {
			'type': 'button',
			'class': 'zmesh-btn zmesh-btn-sm zmesh-fp-arrange-btn',
			'click': autoArrange
		}, _('Auto Arrange'));
		var resetBtn = (planId !== 'custom' && floorplan.hasPlanEdits(planId)) ? E('button', {
			'type': 'button',
			'class': 'zmesh-btn zmesh-btn-sm zmesh-fp-reset-btn',
			'click': function() {
				floorplan.resetPlanEdits(planId);
				ui.hideModal();
				self.mountContent(container, data);
				ui.addTimeLimitedNotification(null, E('p', {}, _('Floor plan restored to its default layout')), 3000, 'notice');
			}
		}, _('Restore Default Layout')) : '';
		var cancelBtn = E('button', { 'type': 'button', 'class': 'zmesh-btn', 'data-dismiss': 'modal', 'click': ui.hideModal }, [ _('Cancel') ]);
		var saveBtn = E('button', { 'type': 'button', 'class': 'zmesh-btn zmesh-btn-primary zmesh-fp-save-btn', 'click': save }, _('Save'));

		var editorMergeBtn = E('button', {
			'type': 'button',
			'class': 'zmesh-btn zmesh-fp-editor-merge-btn',
			'aria-pressed': 'false',
			'title': _('View multiple floors together with cross-floor router coverage'),
			'click': function() {
				editorMerge = !editorMerge;
				editorMergeBtn.classList.toggle('is-on', editorMerge);
				editorMergeBtn.setAttribute('aria-pressed', editorMerge ? 'true' : 'false');
				refreshPreview();
			}
		}, [ _('Merge Floors Preview') ]);
		var editorViewBtn = E('button', {
			'type': 'button',
			'class': 'zmesh-btn zmesh-fp-editor-view-btn',
			'click': function() {
				editorIso = !editorIso;
				if (floorplan.setView3D)
					floorplan.setView3D(editorIso);
				editorViewBtn.textContent = editorIso ? _('3D Isometric View') : _('2D Flat View');
				refreshPreview();
			}
		}, [ editorIso ? _('3D Isometric View') : _('2D Flat View') ]);

		/* Session-level undo / redo over persisted plan state (see floorplan.js).
		 * Restore re-reads the persisted rooms so the editor draft stays in sync. */
		function applyRestoredPlan() {
			draft = floorplan.getEditableRooms(planId);
			lastEditedId = draft.length ? draft[draft.length - 1].id : null;
			buildList();
			refreshPreview();
			syncUndoBtns();
		}
		function syncUndoBtns() {
			undoBtn.disabled = !floorplan.planCanUndo || !floorplan.planCanUndo();
			redoBtn.disabled = !floorplan.planCanRedo || !floorplan.planCanRedo();
		}
		var undoBtn = E('button', {
			'type': 'button',
			'class': 'zmesh-btn zmesh-btn-sm zmesh-fp-undo-btn',
			'title': _('Undo'),
			'aria-label': _('Undo'),
			'click': function() {
				if (!floorplan.planCanUndo())
					return;
				if (floorplan.planUndo())
					applyRestoredPlan();
			}
		}, [ '↶' ]);
		var redoBtn = E('button', {
			'type': 'button',
			'class': 'zmesh-btn zmesh-btn-sm zmesh-fp-redo-btn',
			'title': _('Redo'),
			'aria-label': _('Redo'),
			'click': function() {
				if (!floorplan.planCanRedo())
					return;
				if (floorplan.planRedo())
					applyRestoredPlan();
			}
		}, [ '↷' ]);

		/* Two-point scale calibration: click two points on the preview, enter
		 * the real distance in metres. Replaces the template-derived ppm. */
		var calibWrap = E('span', { 'class': 'zmesh-fp-calib-wrap' });
		var calibPanel = E('span', { 'class': 'zmesh-fp-calib-panel', 'style': 'display:none;' });
		var calibBtn = E('button', {
			'type': 'button',
			'class': 'zmesh-btn zmesh-btn-sm zmesh-fp-calib-btn',
			'title': _('Calibrate scale'),
			'aria-label': _('Calibrate scale'),
			'click': function() {
				calibPanelOpen = !calibPanelOpen;
				renderCalibPanel();
			}
		}, [ _('Calibrate scale') ]);
		calibWrap.appendChild(calibBtn);
		calibWrap.appendChild(calibPanel);
		function renderCalibPanel() {
			calibPanel.textContent = '';
			calibPanel.style.display = calibPanelOpen ? 'inline-flex' : 'none';
			if (!calibPanelOpen)
				return;
			if (calibMode) {
				calibPanel.appendChild(E('button', {
					'type': 'button',
					'class': 'zmesh-btn zmesh-btn-sm zmesh-fp-calib-stop',
					'click': function() {
						calibMode = false;
						calibPts = [];
						clearStatus();
						renderCalibPanel();
						refreshPreview();
					}
				}, [ _('Stop calibration') ]));
				return;
			}
			calibPanel.appendChild(E('button', {
				'type': 'button',
				'class': 'zmesh-btn zmesh-btn-sm zmesh-fp-calib-start',
				'click': function() {
					calibMode = true;
					calibPts = [];
					renderCalibPanel();
					refreshPreview();
					setStatus(_('Click two points on the plan to measure a known distance.') + ' (0/2)', false);
				}
			}, [ _('Start calibration') ]));
			if (floorplan.getPlanCalib && floorplan.getPlanCalib(planId)) {
				calibPanel.appendChild(E('button', {
					'type': 'button',
					'class': 'zmesh-btn zmesh-btn-sm zmesh-fp-calib-clear',
					'click': function() {
						if (floorplan.clearPlanCalibration(planId))
							ui.addTimeLimitedNotification(null, E('p', {}, _('Calibration cleared')), 3000, 'notice');
						buildList();
						refreshPreview();
					}
				}, [ _('Clear calibration') ]));
			}
		}
		function promptCalibrationLength(p1, p2) {
			var input = E('input', {
				'type': 'number',
				'class': 'zmesh-input zmesh-input-sm zmesh-fp-calib-input',
				'min': '0.01',
				'step': '0.01',
				'aria-label': _('Enter the real length between the two points (meters)')
			});
			var errEl = E('div', { 'class': 'alert-message danger', 'style': 'display:none;margin:8px 0 0;' });
			var saveBtn = E('button', {
				'type': 'button',
				'class': 'btn zmesh-btn zmesh-btn-primary zmesh-fp-calib-save'
			}, _('Save'));
			function submit() {
				var m = parseFloat(String(input.value == null ? '' : input.value).trim());
				if (!isFinite(m) || m <= 0 ||
					!floorplan.setPlanCalibration(planId, p1, p2, m)) {
					errEl.textContent = _('Invalid calibration length.');
					errEl.style.display = '';
					return;
				}
				ui.hideModal();
				ui.addTimeLimitedNotification(null, E('p', {}, _('Calibration saved')), 3000, 'notice');
				clearStatus();
				buildList();
				refreshPreview();
			}
			saveBtn.addEventListener('click', submit);
			var body = E('div', { 'class': 'zmesh-modal zmesh-fp-calib-modal' }, [
				E('div', { 'class': 'zmesh-sub' }, _('Enter the real length between the two points (meters)')),
				input,
				errEl,
				E('div', { 'class': 'button-row', 'style': 'display:flex;gap:8px;justify-content:flex-end;margin-top:14px;' }, [
					E('button', { 'type': 'button', 'class': 'zmesh-btn', 'click': ui.hideModal }, _('Cancel')),
					saveBtn
				])
			]);
			ui.showModal([ _('Calibrate scale') ], [ body ], 'cbi-modal', 'zmesh-fp-calib-modal');
			try { input.focus(); } catch (e) {}
		}
		function onCalibClick(ev) {
			if (!calibMode)
				return;
			var svgEl = ev.currentTarget || ev.target;
			if (!svgEl || typeof floorplan.svgPlanPoint !== 'function')
				return;
			if (typeof ev.stopPropagation === 'function')
				ev.stopPropagation();
			var pt = floorplan.svgPlanPoint(svgEl, ev);
			if (!pt)
				return;
			calibPts.push(pt);
			if (calibPts.length < 2) {
				setStatus(_('Click two points on the plan to measure a known distance.') + ' (1/2)', false);
				return;
			}
			var p1 = calibPts[0], p2 = calibPts[1];
			calibMode = false;
			calibPts = [];
			promptCalibrationLength(p1, p2);
			renderCalibPanel();
		}

		var body = E('div', { 'class': 'zmesh-modal zmesh-fp-editor' }, [
			E('div', { 'class': 'zmesh-fp-editor-grid' }, [
				E('div', { 'class': 'zmesh-fp-editor-left' }, [
					E('div', { 'class': 'zmesh-fp-editor-planname' }, [ planName ]),
					stage,
					totalEl,
					E('div', { 'class': 'zmesh-fp-editor-note' }, _('Drag a room in the preview to reposition it; network devices stay in place. Changing width/length or area updates the room shape in real time; other rooms move aside automatically and the whole plan is rescaled to fit. Custom room names are saved and displayed as typed.'))
				]),
				E('div', { 'class': 'zmesh-fp-editor-right' }, [
					E('div', { 'class': 'zmesh-fp-editor-tools' }, [ undoBtn, redoBtn, editorViewBtn, editorMergeBtn, addBtn, arrangeBtn, calibWrap ]),
					listEl,
					statusEl
				])
			]),
			E('div', { 'class': 'zmesh-fp-editor-foot' }, [
				E('div', { 'class': 'zmesh-fp-editor-foot-left' }, [ resetBtn ]),
				E('div', { 'class': 'button-row zmesh-fp-editor-foot-right' }, [ cancelBtn, saveBtn ])
			])
		]);
		buildList();
		refreshPreview();
		syncUndoBtns();
		ui.showModal([ _('Edit Floor Plan Rooms') ], [ body ], 'cbi-modal', 'zmesh-fp-editor-modal');
	},

	addFloorplanRoom: function(container, data, nx, ny, openEditor) {
		var self = this;
		var planId = floorplan.getPlanId();
		try {
			var res = floorplan.addRoomAtPosition(planId, nx, ny);
			if (res && res.ok === false)
				throw new Error(_('Failed to save floor plan changes.'));
			ui.hideModal();
			self.mountContent(container, data);
			ui.addTimeLimitedNotification(null, E('p', {}, _('Room added. Drag it to reposition or edit its name and dimensions.')), 3000, 'notice');
			if (openEditor)
				self.openFloorplanEditor(container, data);
		} catch (err) {
			ui.addTimeLimitedNotification(null, E('p', {}, [ api.safeErrorText(err, _('Failed to save floor plan changes.')) ]), 4000, 'danger');
		}
	},

	openRoomActionModal: function(container, data, roomId, nx, ny) {
		var self = this;
		var planId = floorplan.getPlanId();
		var rooms = floorplan.getEditableRooms(planId);
		var rm = null;
		for (var i = 0; i < rooms.length; i++) {
			if (rooms[i].id === roomId) {
				rm = rooms[i];
				break;
			}
		}
		var title = rm ? (floorplan.roomDisplayName(rm) || _('Room')) : _('Room Actions');
		function refresh() {
			ui.hideModal();
			self.mountContent(container, data);
		}
		var body = E('div', { 'class': 'zmesh-room-actions' }, [
			E('div', { 'class': 'zmesh-sub' }, _('Drag a room to move it; network devices stay in place.')),
			E('div', { 'class': 'zmesh-room-actions-btns' }, [
				rm ? E('button', {
					'type': 'button',
					'class': 'zmesh-btn zmesh-btn-primary',
					'click': function() {
						ui.hideModal();
						self.openFloorplanEditor(container, data);
					}
				}, _('Edit Room')) : '',
				E('button', {
					'type': 'button',
					'class': 'zmesh-btn' + (rm ? '' : ' zmesh-btn-primary'),
					'click': function() { self.addFloorplanRoom(container, data, nx, ny, true); }
				}, [ rm ? _('Add Room Here') : _('Add Room') ]),
				(rm && rooms.length > 1) ? E('button', {
					'type': 'button',
					'class': 'zmesh-btn zmesh-btn-danger',
					'click': function() {
						try {
							var res = floorplan.removeEditableRoom(planId, roomId);
							if (res && res.ok === false)
								throw new Error(_('At least one room must remain.'));
							refresh();
							ui.addTimeLimitedNotification(null, E('p', {}, _('Room removed')), 3000, 'notice');
						} catch (err) {
							ui.addTimeLimitedNotification(null, E('p', {}, [ api.safeErrorText(err, _('Failed to save floor plan changes.')) ]), 4000, 'danger');
						}
					}
				}, _('Delete Room')) : '',
				E('button', { 'type': 'button', 'class': 'zmesh-btn', 'click': ui.hideModal }, _('Cancel'))
			])
		]);
		ui.showModal([ title ], [ body ], 'cbi-modal', 'zmesh-room-actions-modal');
	},


	showGroupDetailModal: function(groupItem, container, d) {
		var self = this;
		var grp = groupItem.group;
		var planId = floorplan.getActivePlan().id;
		var nodes = Array.isArray(d && d.nodes) ? d.nodes : [];
		var onlineEntries = Array.isArray(groupItem.onlineEntries) ? groupItem.onlineEntries : [];
		var offlineIds = Array.isArray(groupItem.offlineIds) ? groupItem.offlineIds : [];
		var rows = onlineEntries.map(function(oe) {
			var c = oe.client;
			var pNode = oe.node;
			var sig = (c.signal !== null && c.signal !== undefined) ? (c.signal + ' dBm') : '-';
			var spd = api.formatSpeedShort(c.port_speed_mbps || c.tx_mbps || c.rx_mbps);
			var upM = Number(c.rx_mbps || 0) || '-';
			var downM = Number(c.tx_mbps || 0) || '-';
			var wifiRate = (upM !== '-' || downM !== '-') ? ('↑ ' + upM + ' / ↓ ' + downM + ' Mbps') : _('IEEE 1905.1 Report');
			var rate = (c.conn_type === 'wired') ?
				(spd ? ((_('Wired Direct') + ' ') + spd) : _('Wired Access')) :
				((c.conn_type === 'lan') ? _('Shared Port (rate/medium unknown)') : wifiRate);
			var hostCell = E('span', { 'style': 'display:inline-flex;align-items:center;gap:4px;' }, [
				E('span', {}, [ String(c.alias || c.hostname || c.ip || c.mac || '-') ])
			]);
			api.decorateOUI(hostCell, c.mac, false);
			var pLabel = String((pNode && (pNode.alias || pNode.hostname || pNode.node_id)) || '-');
			return E('tr', {}, [
				E('td', {}, hostCell),
				E('td', { 'style': 'font-family:var(--zmesh-mono);font-size:12px;' }, [
					E('div', {}, [ String(c.ip || '-') ]),
					E('div', { 'style': 'color:var(--zmesh-muted);' }, [ String(c.mac || '-') ])
				]),
				E('td', {}, [ pLabel ]),
				E('td', {}, E('div', { 'style': 'display:flex;gap:4px;flex-wrap:wrap;' }, api.renderClientBandPills(c))),
				E('td', {}, [ sig ]),
				E('td', {}, [ rate ]),
				E('td', {}, c.mac ? E('button', {
					'type': 'button',
					'class': 'btn zmesh-btn zmesh-btn-sm',
					'click': function() {
						api.openClientActionModal(c, pNode, nodes, function() {
							if (container)
								self.refresh(container);
						}, function() {
							self.showGroupDetailModal(groupItem, container, d);
						});
					}
				}, _('Manage')) : '')
			]);
		});
		var blocks = [
			E('div', { 'class': 'zmesh-table-wrap' }, [
				E('table', { 'class': 'zmesh-table' }, [
					E('thead', {}, E('tr', {}, [
						E('th', {}, _('Client Name')),
						E('th', {}, 'IP / MAC'),
						E('th', {}, api.fpText('Node', '所属节点')),
						E('th', {}, _('Band / Ethernet Port')),
						E('th', {}, _('Signal Strength')),
						E('th', {}, _('Link Rate')),
						E('th', {}, _('Action'))
					])),
					E('tbody', {}, rows.length ? rows : [
						E('tr', {}, E('td', { 'colspan': 7, 'style': 'text-align:center;padding:16px;' },
							api.fpText('No online clients in this group', '该分组当前暂无在线终端')))
					])
				])
			])
		];
		if (offlineIds.length) {
			blocks.push(E('div', { 'style': 'margin-top:10px;display:flex;gap:6px;flex-wrap:wrap;align-items:center;' }, [
				E('span', { 'class': 'zmesh-sub', 'style': 'margin:0;' }, api.fpText('Offline members:', '离线成员：'))
			].concat(offlineIds.map(function(mid) { return api.pill('muted', mid); }))));
		}
		var footer = E('div', { 'class': 'button-row', 'style': 'margin-top:14px;display:flex;justify-content:flex-end;align-items:center;gap:8px;flex-wrap:wrap;' }, [
			E('button', { 'type': 'button', 'class': 'btn cbi-button cbi-button-neutral zmesh-btn', 'click': ui.hideModal }, [ _('Close') ]),
			E('button', {
				'type': 'button',
				'class': 'btn cbi-button-negative zmesh-btn zmesh-btn-danger zmesh-fp-ungroup-btn',
				'click': function() {
					api.deleteFloorplanGroup(planId, grp.id, container);
					ui.hideModal();
					ui.addTimeLimitedNotification(null, E('p', {}, [ api.fpText('Split "%s" back into separate clients', '已拆分「%s」，终端已恢复独立显示').format(grp.name) ]), 2600, 'notice');
					self.mountContent(container, d);
				}
			}, [ api.fpText('Split Clients', '拆分为独立终端') ]),
			E('button', {
				'type': 'button',
				'class': 'btn zmesh-btn zmesh-btn-primary zmesh-fp-editgroup-btn',
				'click': function() {
					ui.hideModal();
					self.openFloorplanGroupModal(container, d, grp.id);
				}
			}, [ api.fpText('Edit Group', '编辑分组') ])
		]);
		ui.showModal([ grp.name || '' ], [
			E('div', { 'class': 'zmesh-modal' }, [
				E('div', { 'class': 'zmesh-node-detail-scroll' }, blocks),
				footer
			])
		], 'cbi-modal', 'zmesh-node-detail-modal');
	},

	openFloorplanGroupModal: function(container, d, editGroupId) {
		var self = this;
		var planId = floorplan.getActivePlan().id;
		var groups = api.getFloorplanGroups(planId);
		var editing = editGroupId ? groups.find(function(g) { return g.id === editGroupId; }) : null;
		var nodes = Array.isArray(d && d.nodes) ? d.nodes : [];
		var memberOwner = {};
		groups.forEach(function(g) {
			g.members.forEach(function(m) { memberOwner[m] = g; });
		});
		var allClients = [];
		var seenCid = {};
		nodes.forEach(function(n) {
			var nName = String(n.alias || n.hostname || n.node_id || '-');
			(Array.isArray(n.clients) ? n.clients : []).forEach(function(c) {
				var cid = api.fpClientId(c);
				if (!cid || seenCid[cid])
					return;
				seenCid[cid] = true;
				allClients.push({ cid: cid, client: c, nodeName: nName, offline: false });
			});
		});
		if (editing) {
			editing.members.forEach(function(cid) {
				if (!seenCid[cid]) {
					seenCid[cid] = true;
					allClients.push({ cid: cid, client: { mac: cid, hostname: cid }, nodeName: api.fpText('Offline', '离线'), offline: true });
				}
			});
		}
		var selected = {};
		if (editing)
			editing.members.forEach(function(cid) { selected[cid] = true; });
		var nameInput = E('input', {
			'type': 'text',
			'class': 'zmesh-input zmesh-input-sm zmesh-fp-group-name',
			'maxlength': '24',
			'value': editing ? editing.name : '',
			'placeholder': '',
			'style': 'flex:1;min-width:180px;'
		});
		var errEl = E('div', { 'class': 'alert-message danger', 'style': 'display:none;margin:8px 0 0;' });
		var existingSection = '';
		if (groups.length) {
			existingSection = E('div', {
				'style': 'margin-bottom:14px;padding:10px 12px;background:var(--zmesh-surface-alt);border:1px solid var(--zmesh-border);border-radius:var(--zmesh-radius-sm);'
			}, [
				E('div', { 'style': 'font-size:12px;font-weight:700;margin-bottom:8px;' },
					api.fpText('Existing Merged Groups', '已创建的合并分组')),
				E('div', { 'style': 'display:flex;flex-direction:column;gap:6px;' }, groups.map(function(g) {
					return E('div', {
						'style': 'display:flex;align-items:center;justify-content:space-between;gap:8px;flex-wrap:wrap;padding:6px 8px;background:var(--zmesh-surface);border:1px solid var(--zmesh-border);border-radius:6px;'
					}, [
						E('div', { 'style': 'min-width:0;' }, [
							E('strong', { 'style': 'font-size:12.5px;' }, [ g.name ]), ' ',
							E('span', { 'class': 'zmesh-sub', 'style': 'font-size:11.5px;' }, api.fpText('(%d clients)', '（%d 台）').format(g.members.length))
						]),
						E('div', { 'style': 'display:flex;gap:6px;' }, [
							E('button', {
								'type': 'button',
								'class': 'btn zmesh-btn zmesh-btn-sm',
								'click': function() {
									ui.hideModal();
									self.openFloorplanGroupModal(container, d, g.id);
								}
							}, api.fpText('Edit', '编辑')),
							E('button', {
								'type': 'button',
								'class': 'btn cbi-button-negative zmesh-btn zmesh-btn-sm zmesh-btn-danger',
								'click': function() {
									api.deleteFloorplanGroup(planId, g.id, container);
									ui.hideModal();
									self.mountContent(container, d);
									self.openFloorplanGroupModal(container, d, editing && editing.id !== g.id ? editing.id : null);
								}
							}, api.fpText('Split', '拆分'))
						])
					]);
				}))
			]);
		}
		var cliRows = allClients.map(function(it) {
			var owner = memberOwner[it.cid];
			var inOther = (owner && (!editing || owner.id !== editing.id));
			var cb = E('input', {
				'type': 'checkbox',
				'class': 'zmesh-fp-group-cb',
				'data-cid': it.cid,
				'checked': selected[it.cid] ? 'checked' : null
			});
			cb.addEventListener('change', function() {
				if (cb.checked)
					selected[it.cid] = true;
				else
					delete selected[it.cid];
				errEl.style.display = 'none';
			});
			var disp = String(it.client.alias || it.client.hostname || it.client.ip || it.cid);
			var sub = (it.client.ip ? it.client.ip + ' · ' : '') + it.nodeName;
			return E('label', {
				'style': 'display:flex;align-items:center;gap:8px;padding:7px 10px;border:1px solid var(--zmesh-border);border-radius:8px;cursor:pointer;background:var(--zmesh-surface);'
			}, [
				cb,
				E('div', { 'style': 'flex:1;min-width:0;' }, [
					E('div', { 'style': 'font-size:12.5px;font-weight:600;overflow:hidden;text-overflow:ellipsis;white-space:nowrap;' }, [ disp ]),
					E('div', { 'style': 'font-size:11px;color:var(--zmesh-muted);font-family:var(--zmesh-mono);' }, [ sub ])
				]),
				inOther ? api.pill('cyan', api.fpText('In %s', '在「%s」').format(owner.name)) :
					(it.offline ? api.pill('muted', api.fpText('Offline', '离线')) : '')
			]);
		});
		var formBox = E('div', {}, [
			E('div', { 'style': 'font-size:12.5px;font-weight:700;margin-bottom:8px;' },
				[ editing ? api.fpText('Edit Group: %s', '编辑分组：%s').format(editing.name) : api.fpText('Create New Merged Group', '新建合并分组') ]),
			E('div', { 'style': 'display:flex;align-items:center;gap:8px;flex-wrap:wrap;margin-bottom:10px;' }, [
				E('span', { 'style': 'font-size:12px;font-weight:600;white-space:nowrap;' }, api.fpText('Name', '分组名')),
				nameInput
			]),
			E('div', { 'class': 'zmesh-sub', 'style': 'margin-bottom:8px;' },
				api.fpText('Select at least 2 clients (you can also drag one client card onto another directly on the floor plan).', '请至少勾选 2 台终端（也可以在户型图中直接将一个终端拖到另一个终端上松开合并）。')),
			E('div', { 'style': 'display:grid;grid-template-columns:repeat(auto-fill,minmax(220px,1fr));gap:6px;max-height:290px;overflow-y:auto;padding-right:2px;' },
				cliRows.length ? cliRows : [ E('div', { 'class': 'zmesh-sub' }, api.fpText('No clients available', '暂无可合并终端')) ]),
			errEl
		]);
		var saveBtn = E('button', {
			'type': 'button',
			'class': 'btn zmesh-btn zmesh-btn-primary zmesh-fp-group-save',
			'click': function() {
				var mems = Object.keys(selected);
				if (mems.length < 2) {
					errEl.textContent = api.fpText('Please select at least 2 clients to merge.', '请至少选择 2 台终端进行合并。');
					errEl.style.display = '';
					return;
				}
				var rawName = nameInput.value.trim();
				if (!rawName)
					rawName = api.nextFloorplanGroupName(planId);
				var saved = api.upsertFloorplanGroup(planId, { id: editing ? editing.id : '', name: rawName, members: mems }, container);
				if (saved) {
					ui.hideModal();
					ui.addTimeLimitedNotification(null, E('p', {}, [ api.fpText('Saved group "%s" (%d clients)', '已保存合并分组「%s」（%d 台终端）').format(saved.name, saved.members.length) ]), 2600, 'notice');
					self.mountContent(container, d);
				}
			}
		}, [ editing ? api.fpText('Save Group', '保存分组') : api.fpText('Merge Selected', '创建合并分组') ]);
		var footer = E('div', { 'class': 'button-row', 'style': 'margin-top:14px;display:flex;justify-content:flex-end;align-items:center;gap:8px;flex-wrap:wrap;' }, [
			E('button', { 'type': 'button', 'class': 'btn cbi-button cbi-button-neutral zmesh-btn', 'click': ui.hideModal }, _('Cancel')),
			saveBtn
		]);
		ui.showModal([ api.fpText('Merge Floor Plan Clients', '合并户型图终端') ], [
			E('div', { 'class': 'zmesh-modal' }, [
				E('div', { 'class': 'zmesh-node-detail-scroll' }, [ existingSection, formBox ]),
				footer
			])
		], 'cbi-modal', 'zmesh-node-detail-modal');
	},

	renderContent: function(data, container) {
		var self = this;
		self._zmeshCovBar = null;
		var d = data || {};
		var caps = d.wpad_caps || {};
		var isEnabled = !!d.enabled;
		var isFttrSlave = !!d.fttr_slave;
		var isFttrDisabled = !!d.fttr_user_disabled;
		var isAgent = (isEnabled && d.role === 'agent');
		var isUncfg = false;
		var pairRem = isEnabled ? Number(d.pair_remaining || 0) : 0;
		self.pairRemainLocal = pairRem;

		function unbindClick() {
			api.confirmModal(
				_('Unbind & Restore Standalone Router'),
				_('Confirm unbinding from the current Mesh cluster and restoring the standalone 192.168.1.1 router and DHCP configuration?'),
				_('Confirm Unbind'),
				function() {
					self.busy = true;
					return api.meshAction({ cmd: 'unbind' }).then(function(r) {
						self.busy = false;
						if (r && r.ok === false)
							return r;
						ui.addTimeLimitedNotification(null, E('p', {}, _('Unbind initiated; device is reverting to standalone router IP (default 192.168.1.1)')), 4000, 'notice');
						self.refresh(container);
						return r;
					}).catch(function(err) {
						self.busy = false;
						throw err;
					});
				}
			);
		}

		function rejoinClick() {
			self.busy = true;
			api.rejoin().then(function(r) {
				self.busy = false;
				if (r && r.ok === false) {
					ui.addTimeLimitedNotification(null, E('p', {}, [ String(r.error || '') ]), 4000, 'danger');
					return;
				}
				ui.addTimeLimitedNotification(null, E('p', {}, _('FTTR automatic adoption re-enabled; zmesh-agent will re-probe the upstream OLT')), 4000, 'notice');
				self.refresh(container);
			}).catch(function() {
				self.busy = false;
			});
		}

		var ctrlUrl = isAgent ? api.formatControllerUrl(d.controller_ip) : '';
		var nodes = Array.isArray(d.nodes) ? d.nodes : [];
		var neighbors = Array.isArray(d.discovered_neighbors) ? d.discovered_neighbors : [];
		var rogueAlerts = Array.isArray(d.rogue_dhcp_alerts) ? d.rogue_dhcp_alerts : [];
		var hasAnyLedCap = nodes.some(function(n) {
			return n.online !== false && n.capabilities && n.capabilities.led;
		});
		var csum = d.client_summary || {};
		var sum5gMlo = Number(csum.wifi_5g || 0) + Number(csum.wifi_6g || 0) + Number(csum.wifi_mlo || 0);
		var sum2g = Number(csum.wifi_2g || 0);
		var sumWired = Number(csum.wired || 0);

		return E('div', { 'class': 'zmesh-root' }, [
			isFttrSlave ? E('div', { 'class': 'zmesh-banner' }, [
				E('span', {}, _('This device is adopted as an FTTR Sub-ONT Mesh Agent (zmeshd controller stopped to yield to the upstream Master OLT). Click the button on the right to unbind and restore standalone router mode.')),
				E('button', { 'type': 'button', 'class': 'zmesh-btn zmesh-btn-danger', 'click': unbindClick }, _('Unbind & Restore Standalone Router'))
			]) : '',

			(!isFttrSlave && isFttrDisabled) ? E('div', { 'class': 'zmesh-banner zmesh-banner-warn' }, [
				E('span', {}, _('FTTR automatic adoption is paused after a manual unbind or after Mesh was switched off here. Re-enable it to allow this device to rejoin an upstream ZWRT FTTR Master.')),
				E('button', { 'type': 'button', 'class': 'zmesh-btn zmesh-btn-primary', 'click': rejoinClick }, _('Re-enable FTTR Auto-Adoption'))
			]) : '',

			(!isEnabled && !isFttrSlave) ? E('div', { 'class': 'zmesh-banner zmesh-banner-warn' }, [
				E('span', {}, _('Mesh is currently disabled (background daemon stopped, using no system resources). To enable Mesh networking and wireless sync, go to Quick Setup, check “Enable Mesh”, and save.')),
				E('a', { 'class': 'zmesh-btn zmesh-btn-primary', 'href': L.url('admin/network/zmesh/quick') }, _('Go to Enable Mesh'))
			]) : '',

			pairRem > 0 ? self.renderPairPanel(d, pairRem, container) : '',

			rogueAlerts.length ? E('div', { 'class': 'zmesh-banner zmesh-banner-err' }, [
				E('div', { 'style': 'display:flex;flex-direction:column;gap:4px;' }, rogueAlerts.map(function(ra) {
					return E('span', {}, [ _('Conflicting Gateway / Miswired LAN Port Alert [') + (ra.port || 'br-lan') + ' · ' + (ra.vendor || 'OEM') + ' ' + (ra.mac || '') + ']: ' + (ra.hint || ((_('Conflicting gateway detected:') + ' ') + (ra.rogue_ip || ''))) ]);
				}))
			]) : '',

			(d.ac_overview && Number(d.ac_overview.active_wids_alerts || 0) > 0) ? E('div', { 'class': 'zmesh-banner zmesh-banner-err zmesh-wids-banner' }, [
				E('div', { 'style': 'display:flex;flex-direction:column;gap:4px;flex:1;' }, [
					E('strong', {}, [ _('Passive WIDS Rogue-SSID Alert:') + ' ' + String(d.ac_overview.active_wids_alerts) + ' ' + _('confirmed spoofed BSSID(s) detected (0 active deauth sent)') ]),
					E('div', { 'class': 'zmesh-sub' }, (Array.isArray(d.ac_overview.wids_alerts) ? d.ac_overview.wids_alerts : []).filter(function(a) {
						return a.active && !a.acknowledged;
					}).slice(0, 3).map(function(a) {
						return E('div', {}, [ 'SSID ' + String(a.spoofed_ssid || '-') + ' · Rogue ' + String(a.rogue_bssid || '-') + ' · CH ' + String(a.channel || '-') + ' (' + String(a.rssi_dbm || '-') + ' dBm)' ]);
					}))
				]),
				E('div', { 'style': 'display:flex;gap:6px;flex-wrap:wrap;align-items:center;' }, [
					E('button', {
						'type': 'button',
						'class': 'zmesh-btn zmesh-btn-sm',
						'click': function() {
							api.acWidsAck({ all: true }).then(function() {
								self.refresh(container);
							});
						}
					}, _('Acknowledge All')),
					E('a', { 'class': 'zmesh-btn zmesh-btn-sm zmesh-btn-primary', 'href': L.url('admin/network/zmesh/security') }, _('Open WIDS Guard'))
				])
			]) : '',

			d.pair_conflict_mac ? E('div', { 'class': 'zmesh-banner zmesh-banner-warn' }, [
				E('span', {}, [ _('Multi-controller conflict alert: Another controller (') + d.pair_conflict_mac + _(') also has pairing active. This device is locked as controller and will not demote; to adopt the other device as an agent, unbind or reset it first.') ])
			]) : '',

			(d.sched_mute_all || d.sched_mute_guest || d.sched_mute_led || d.guest_remaining_sec > 0) ? E('div', { 'class': 'zmesh-banner zmesh-banner-warn' }, [
				E('span', {},
					[ d.sched_mute_all ?
						_('Wi-Fi is off by schedule and comes back by itself. Wired connections and the backhaul keep working.') :
						(d.sched_mute_guest ?
							_('Guest Wi-Fi is off by schedule and comes back by itself.') :
							(d.sched_mute_led ?
								_('LEDs are off by schedule and come back by themselves.') :
								(_('Guest Wi-Fi timer active; auto-off in ~') + Math.ceil(d.guest_remaining_sec / 60) + (' ' + _('min.'))))) ])
			]) : '',

			(isAgent || isUncfg) ? E('div', { 'class': 'zmesh-banner' }, [
				E('span', {}, [
					isAgent ?
						(_('This device is in Managed Agent mode; Wi-Fi and roaming policies are synced by controller (') + (d.controller_ip || 'L2-1905') + _('). Hold the physical WPS button for ≥8s or click the button on the right to unbind and restore 192.168.1.1.')) :
						_('Mesh is not yet active on this device (silent by default to prevent accidental binding). For a primary gateway without a physical WPS button, click “Start as Controller & Pair”, then press the Mesh / WPS button on the vendor agent; to join as an agent, click “Join Controller as Agent”.')
				]),
				E('div', { 'style': 'display:flex;gap:8px;flex-wrap:wrap;' }, [
					isUncfg ? E('button', {
						'type': 'button',
						'class': 'zmesh-btn zmesh-btn-primary',
						'click': function() { self.triggerWpsPair(container, 'controller'); }
					}, _('Start as Controller & Pair (120s)')) : '',
					E('button', {
						'type': 'button',
						'class': isUncfg ? 'zmesh-btn' : 'zmesh-btn zmesh-btn-primary',
						'click': function() { self.triggerWpsPair(container, 'agent'); }
					}, _('Join Controller as Agent (120s)')),
					(isAgent && d.enabled) ? E('button', {
						'type': 'button',
						'class': 'zmesh-btn zmesh-btn-danger',
						'click': unbindClick
					}, _('Unbind & Restore Standalone Router')) : '',
					ctrlUrl ? E('a', { 'class': 'zmesh-btn', 'href': ctrlUrl }, _('Open Controller Web UI')) : ''
				])
			]) : '',

			(caps.present && (!caps.mesh || !caps.sae)) ? E('div', { 'class': 'zmesh-banner zmesh-banner-warn' }, [
				E('span', {}, _('Note: Current wpad lacks full 802.11s/SAE support; wired, WDS, or EasyMesh backhaul will be preferred.'))
			]) : '',

			E('div', { 'class': 'zmesh-card' }, [
				E('div', { 'class': 'zmesh-head' }, [
					E('div', {}, [
						E('h3', { 'class': 'zmesh-title' }, _('Mesh Network Overview')),
						E('div', { 'class': 'zmesh-sub' }, [ (_('Topology Mode:') + ' ') + api.archLabel(d.arch_mode) + (' ' + _('· Supports wired/wireless backhaul and button pairing for compatible nodes')) ])
					]),
					(isEnabled && !isAgent && !isUncfg) ? E('div', { 'style': 'display:flex;gap:8px;flex-wrap:wrap;' }, [
						hasAnyLedCap ? E('button', {
							'type': 'button',
							'class': 'zmesh-btn',
							'click': function() {
								var turnOff = (d.led_enabled !== false);
								api.meshAction({ cmd: turnOff ? 'all_leds_off' : 'all_leds_on' }).then(function() {
									ui.addTimeLimitedNotification(null, E('p', {}, [ turnOff ? _('Turned off LEDs on capable nodes') : _('Turned on LEDs on capable nodes') ]), 3000, 'notice');
									self.refresh(container);
								});
							}
						}, [ (d.led_enabled === false) ? _('All LEDs On') : _('All LEDs Off') ]) : '',
						E('button', {
							'type': 'button',
							'class': 'zmesh-btn',
							'click': function() {
								api.openAgentlessAdoptModal({}, function() {
									self.refresh(container);
								});
							}
						}, _('Adopt Zero-Inject Node')),
						E('button', {
							'type': 'button',
							'class': 'zmesh-btn',
							'click': function() {
								api.meshAction({ cmd: 'sync_all' }).then(function() {
									ui.addTimeLimitedNotification(null, E('p', {}, _('Configuration sync dispatched to online agents')), 3000, 'notice');
								});
							}
						}, _('Sync Config')),
						E('button', {
							'type': 'button',
							'class': 'zmesh-btn zmesh-btn-primary',
							'click': function() { self.triggerWpsPair(container, 'controller'); }
						}, _('Start Pairing (120s)'))
					]) : ''
				]),
				E('div', { 'class': 'zmesh-stats' }, [
					E('div', { 'class': 'zmesh-stat' }, [
						E('div', { 'class': 'zmesh-stat-k' }, _('Status / Role')),
						E('div', { 'class': 'zmesh-stat-v' }, [ isEnabled ? ((d.service_running ? _('Running') : _('Starting')) + ' · ' + api.roleLabel(d.role)) : _('Disabled') ])
					]),
					E('div', { 'class': 'zmesh-stat' }, [
						E('div', { 'class': 'zmesh-stat-k' }, _('Primary Wi-Fi (SSID)')),
						E('div', { 'class': 'zmesh-stat-v' }, [
							(d.smart_connect === false && d.ssid_5g && d.ssid_5g !== d.ssid) ?
							((d.ssid || '-') + ' / ' + d.ssid_5g + (d.ssid_5gh ? (' / ' + d.ssid_5gh) : '')) :
							((d.ssid || '-') + (d.iot_enabled ? ' + IoT' : '')) ])
					]),
					E('div', { 'class': 'zmesh-stat' }, [
						E('div', { 'class': 'zmesh-stat-k' }, _('Online Nodes')),
						E('div', { 'class': 'zmesh-stat-v' }, [ String(isEnabled ? (d.online_nodes || (d.service_running ? 1 : 0)) : 0) + (' ' + _('units')) ])
					]),
					E('div', { 'class': 'zmesh-stat' }, [
						E('div', { 'class': 'zmesh-stat-k' }, _('Online Clients')),
						E('div', { 'class': 'zmesh-stat-v' }, [ String(isEnabled ? (d.total_clients || 0) : 0) + (' ' + _('units')) ]),
						(isEnabled && d.total_clients > 0) ? E('div', { 'class': 'zmesh-sub', 'style': 'font-size:11.5px;margin-top:2px;' },
							[ '5G/MLO ' + sum5gMlo + ' · 2.4G ' + sum2g +
							(csum.wifi_unknown ? (' · Wi-Fi ' + csum.wifi_unknown) : '') + (' ' + _('· Wired') + ' ') + sumWired ]) : ''
					]),
					d.ac_overview ? E('div', { 'class': 'zmesh-stat' }, [
						E('div', { 'class': 'zmesh-stat-k' }, _('AC 6-Domain & VLAN Convergence')),
						E('div', { 'class': 'zmesh-stat-v' }, [
							String((d.ac_overview.uci_profiles || []).length) + ' ' + _('SSIDs') + ' · ' +
							String((d.ac_overview.uci_groups || []).length) + ' ' + _('Groups') +
							(Number(d.ac_overview.pre_provisioned_nodes || 0) > 0 ? (' · ' + String(d.ac_overview.pre_provisioned_nodes) + ' ' + _('Pre-Prov')) : '')
						]),
						(d.ac_overview.local_domains && d.ac_overview.local_domains.length) ?
							api.renderDomainBadges(d.ac_overview.local_domains) : ''
					]) : ''
				])
			]),

			isEnabled ? (function() {
				var topoStyle = api.getTopoStyle();
				var layoutMode = floorplan.getLayoutMode();
				var isFloorplan = (layoutMode === 'floorplan');
				var activePlan = floorplan.getActivePlan();
				var mergePrefNow = (isFloorplan && floorplan.getFloorMerge) ? floorplan.getFloorMerge() : { enabled: false, floors: [] };
				var stAll = isFloorplan ? floorplan.listFloors() : { items: [], active: 0 };
				var mergeActiveNow = !!(mergePrefNow.enabled && mergePrefNow.floors.length && stAll.items.length > 1);
				var coverageBar;
				var topoSvg = null, topoWrap = null;
				if (!mergeActiveNow) {
					var topoNodeClick = function(n) { self.showNodeDetailModal(n, container, nodes); };
					var topoRenderOpts = {
						style: topoStyle, layout: layoutMode, plan: activePlan,
						onPlacementChanged: function() {
							if (coverageBar)
								coverageBar.refresh();
						},
						onRoomMoved: function(roomId, dxPx, dyPx) {
							try {
								var res = floorplan.translateEditableRoom(activePlan.id, roomId, dxPx, dyPx);
								if (res && res.ok === false)
									throw new Error(_('Failed to save floor plan changes.'));
								self.mountContent(container, d);
							} catch (err) {
								ui.addTimeLimitedNotification(null, E('p', {}, [ api.safeErrorText(err, _('Failed to save floor plan changes.')) ]), 4000, 'danger');
								self.mountContent(container, d);
							}
						},
						onRoomAction: function(roomId, nx, ny) {
							self.openRoomActionModal(container, d, roomId, nx, ny);
						},
						onSelectGroup: function(groupItem) {
							self.showGroupDetailModal(groupItem, container, d);
						},
						onToggleClients: function() {
							self.mountContent(container, d);
						},
						onGroupsChanged: function() {
							self.mountContent(container, d);
						}
					};
					topoSvg = api.renderMeshTopologySvg(nodes, topoNodeClick, topoRenderOpts);
					topoWrap = E('div', { 'class': 'zmesh-topo-wrap' + (topoStyle === 'modern' ? ' zmesh-topo-modern-wrap' : '') + (isFloorplan ? ' zmesh-fp-wrap' : '') }, [ topoSvg ]);
					/* Cached render inputs so a 3D camera change can swap in a fresh
					 * projection SVG without a full mountContent rebuild. */
					topoWrap._zmeshOrbitOpts = { onNodeClick: topoNodeClick, viewOpts: topoRenderOpts };
				}
				var viewCtx = { view: self, container: container, data: d };
				if (isFloorplan)
					coverageBar = renderCoverageBar(topoSvg, activePlan, nodes, viewCtx);
				self._zmeshCovBar = coverageBar || null;
				var mergedPanelsHost = null;
				if (mergeActiveNow) {
					mergedPanelsHost = E('div', { 'class': 'zmesh-fp-merge-grid' });
					var gen = ++mergeRenderGen;
					var pendingBuilds = [];
					/* Panel descriptors kept for the lightweight 3D projection refresh. */
					mergedPanelsHost._zmeshOrbitPanels = pendingBuilds;
					mergePrefNow.floors.forEach(function(fi) {
						if (!stAll.items[fi]) return;
						var flObj = stAll.items[fi];
						var fPlan = floorplan.buildPlanById(flObj.planId);
						if (!fPlan || !(fPlan.width > 0)) return;
						var pTitle = flObj.name + (fi === stAll.active ? (' (' + _('Current Floor') + ')') : '');
						var btnEdit = E('button', { 'type': 'button', 'class': 'zmesh-btn zmesh-btn-sm' }, [ _('编辑房间') ]);
						btnEdit.addEventListener('click', function() {
							floorplan.setActiveFloor(fi);
							self.mountContent(container, d);
							self.openFloorplanEditor(container, d);
						});
						var btnSolo = E('button', { 'type': 'button', 'class': 'zmesh-btn zmesh-btn-sm' }, [ _('单看此层') ]);
						btnSolo.addEventListener('click', function() {
							floorplan.setFloorMerge(false, mergePrefNow.floors);
							floorplan.setActiveFloor(fi);
							self.mountContent(container, d);
						});
						var pBtns = E('div', { 'class': 'zmesh-fp-merge-panel-btns' }, [ btnEdit, btnSolo ]);
						var svgSlot = E('div', { 'class': 'zmesh-fp-merge-panel-svg' });
						mergedPanelsHost.appendChild(E('div', { 'class': 'zmesh-fp-merge-panel' }, [
							E('div', { 'class': 'zmesh-fp-merge-panel-head' }, [
								E('strong', {}, [ pTitle ]),
								E('span', { 'class': 'zmesh-sub' }, [ String(flObj.heightM) + ' m · ' + slabLabel(flObj.slab, floorplan.slabAttenuationDb(flObj.slab)) ]),
								pBtns
							]),
							svgSlot
						]));
						pendingBuilds.push({ fi: fi, plan: fPlan, slot: svgSlot, built: false });
					});
					/* Build first 2 panels synchronously before mount, then 1 panel per
					 * rAF frame so no single frame exceeds the long-task budget; a
					 * generation token and isConnected guard discard stale batches. */
					var stepBatch = function(startIdx, batchSize) {
						if (gen !== mergeRenderGen)
							return;
						var end = Math.min(pendingBuilds.length, startIdx + batchSize);
						for (var bi = startIdx; bi < end; bi++) {
							var it = pendingBuilds[bi];
							/* startIdx===0 runs synchronously before the host is inserted
							 * into the document; later rAF frames check connectivity. */
							if (!it.built && (startIdx === 0 || it.slot.isConnected !== false)) {
								it.built = true;
								it.slot.appendChild(renderFloorMergePanelSvg(it.fi, it.plan, nodes, stAll));
							}
						}
						if (end < pendingBuilds.length) {
							var raf = (typeof window !== 'undefined' && typeof window.requestAnimationFrame === 'function') ?
								window.requestAnimationFrame : function(cb) { return setTimeout(cb, 16); };
							raf(function() { stepBatch(end, 1); });
						}
					};
					stepBatch(0, 2);
					/* The bar's default refresh targets topoSvg, which merge mode replaces.
					 * Route coverage toggles/refreshes to the live merge panel SVGs in small
					 * batches: first 3 synchronously (covers typical <=3 floor homes at once),
					 * remaining panels across rAF frames with a generation token guard. */
					if (coverageBar) {
						var updateMergeHint = function() {
							var hintEl = coverageBar.node.querySelector('.zmesh-fp-cov-hint');
							if (hintEl) {
								var covOn = floorplan.coverageEnabled();
								hintEl.textContent = covOn ? _('Coverage generated from 802.11s signal strength (IE / nl80211, power fallback)') : '';
								hintEl.classList.toggle('is-warn', false);
							}
						};
						var refreshMergeHost = function() {
							var myGen = ++mergeCovBatchGen;
							updateMergeHint();
							var hostSvgs = Array.prototype.slice.call(mergedPanelsHost.querySelectorAll('.zmesh-fp-merge-svg'));
							var covStep = function(idx) {
								if (myGen !== mergeCovBatchGen || mergedPanelsHost.isConnected === false)
									return;
								var end = Math.min(hostSvgs.length, idx + 3);
								for (var k = idx; k < end; k++) {
									var s = hostSvgs[k];
									if (s && s.isConnected !== false && s._zmeshMergeRefresh)
										s._zmeshMergeRefresh();
								}
								if (end < hostSvgs.length) {
									var rafFn = (typeof window !== 'undefined' && typeof window.requestAnimationFrame === 'function') ?
										window.requestAnimationFrame : function(cb) { return setTimeout(cb, 16); };
									rafFn(function() { covStep(end); });
								}
							};
							covStep(0);
						};
						coverageBar.refresh = refreshMergeHost;
						var covInputInMerge = coverageBar.node.querySelector('.zmesh-fp-cov-input');
						if (covInputInMerge) {
							covInputInMerge.addEventListener('change', refreshMergeHost);
							/* Panels already self-run refreshMergeCoverage() on build; only sync hint text here. */
							updateMergeHint();
						}
					}
				}
				/* Lightweight 3D-only refresh: re-render the projection SVG(s) in place
				 * after a camera change instead of remounting the whole content. Never
				 * attaches input listeners — pure SVG replacement. */
				viewCtx.refresh3DProjection = function() {
					if (!container || container.isConnected === false)
						return;
					var replaceChildIn = function(parent, oldEl, newEl) {
						if (!parent || !newEl)
							return;
						if (oldEl && oldEl.parentNode === parent)
							parent.replaceChild(newEl, oldEl);
						else
							parent.appendChild(newEl);
					};
					if (!mergeActiveNow && topoWrap && topoWrap._zmeshOrbitOpts) {
						var opts = topoWrap._zmeshOrbitOpts;
						var oldSvg = topoWrap.querySelector('.zmesh-topo-svg');
						var newSvg = api.renderMeshTopologySvg(d.nodes || nodes || [], opts.onNodeClick, opts.viewOpts);
						replaceChildIn(topoWrap, oldSvg, newSvg);
						if (coverageBar && coverageBar._zmeshSetActiveSvg)
							coverageBar._zmeshSetActiveSvg(newSvg);
						if (coverageBar && coverageBar._zmeshRefreshCoverage)
							coverageBar._zmeshRefreshCoverage();
						if (coverageBar && coverageBar._zmeshUpdateCamButtons)
							coverageBar._zmeshUpdateCamButtons();
					} else if (mergeActiveNow && mergedPanelsHost && mergedPanelsHost._zmeshOrbitPanels) {
						var stAll2 = floorplan.listFloors ? floorplan.listFloors() : { items: [], active: 0 };
						var panels = mergedPanelsHost._zmeshOrbitPanels;
						/* Skip panels that have not finished their lazy build yet. */
						var projTargets = panels.filter(function(it) { return it && it.built && it.slot; });
						var projGen = ++mergeProjGen;
						var projStep = function(startIdx, batchSize) {
							if (projGen !== mergeProjGen || mergedPanelsHost.isConnected === false)
								return;
							var end = Math.min(projTargets.length, startIdx + batchSize);
							for (var pi = startIdx; pi < end; pi++) {
								var pit = projTargets[pi];
								if (pit.slot.isConnected === false)
									continue;
								/* it.built stays true while the SVG child is replaced. */
								replaceChildIn(pit.slot, pit.slot.firstChild,
									renderFloorMergePanelSvg(pit.fi, pit.plan, d.nodes || nodes || [], stAll2));
							}
							if (end < projTargets.length) {
								var projRaf = (typeof window !== 'undefined' && typeof window.requestAnimationFrame === 'function') ?
									window.requestAnimationFrame : function(cb) { return setTimeout(cb, 16); };
								projRaf(function() { projStep(end, 1); });
							}
						};
						projStep(0, 2);
						if (coverageBar && coverageBar._zmeshUpdateCamButtons)
							coverageBar._zmeshUpdateCamButtons();
					}
				};
				var layoutSwitch = E('div', { 'class': 'zmesh-style-switch zmesh-layout-switch', 'role': 'group', 'aria-label': _('Layout Mode') }, [
					E('button', {
						'type': 'button',
						'class': 'zmesh-style-btn zmesh-layout-btn' + (!isFloorplan ? ' is-active' : ''),
						'data-layout': 'topology',
						'aria-pressed': !isFloorplan ? 'true' : 'false',
						'click': function() {
							if (floorplan.getLayoutMode() === 'topology')
								return;
							floorplan.setLayoutMode('topology');
							self.topoExpanded = false;
							self.topoCustomHeight = '';
							self.mountContent(container, d);
						}
					}, _('Topology')),
					E('button', {
						'type': 'button',
						'class': 'zmesh-style-btn zmesh-layout-btn' + (isFloorplan ? ' is-active' : ''),
						'data-layout': 'floorplan',
						'aria-pressed': isFloorplan ? 'true' : 'false',
						'click': function() {
							if (floorplan.getLayoutMode() === 'floorplan')
								return;
							floorplan.setLayoutMode('floorplan');
							self.topoExpanded = false;
							self.topoCustomHeight = '';
							self.mountContent(container, d);
						}
					}, _('Floor Plan'))
				]);
				var topoStyleSwitch = E('div', { 'class': 'zmesh-style-switch', 'role': 'group', 'aria-label': _('Topology Style') }, [
					E('button', {
						'type': 'button',
						'class': 'zmesh-style-btn' + (topoStyle === 'classic' ? ' is-active' : ''),
						'aria-pressed': topoStyle === 'classic' ? 'true' : 'false',
						'click': function() {
							if (api.getTopoStyle() === 'classic')
								return;
							api.setTopoStyle('classic');
							self.mountContent(container, d);
						}
					}, _('Classic')),
					E('button', {
						'type': 'button',
						'class': 'zmesh-style-btn' + (topoStyle === 'modern' ? ' is-active' : ''),
						'aria-pressed': topoStyle === 'modern' ? 'true' : 'false',
						'click': function() {
							if (api.getTopoStyle() === 'modern')
								return;
							api.setTopoStyle('modern');
							self.mountContent(container, d);
						}
					}, _('Modern'))
				]);
				var planBtn = isFloorplan ? E('button', {
					'type': 'button',
					'class': 'zmesh-btn zmesh-btn-sm zmesh-fp-plan-btn',
					'title': _('Choose a built-in floor plan or upload a custom image'),
					'click': function() { self.openFloorplanPicker(container, d); }
				}, [ _('Floor Plan:') + ' ' + activePlan.name ]) : '';
				var topoEditBtn = isFloorplan ? E('button', {
					'type': 'button',
					'class': 'zmesh-btn zmesh-btn-sm zmesh-fp-edit-btn',
					'title': _('Edit room names, areas and dimensions, or add rooms'),
					'click': function() { self.openFloorplanEditor(container, d); }
				}, _('Edit Rooms')) : '';
				var topoAddRoomBtn = isFloorplan ? E('button', {
					'type': 'button',
					'class': 'zmesh-btn zmesh-btn-sm zmesh-fp-add-room-btn',
					'title': _('Add a room to this floor plan without moving network devices'),
					'click': function() { self.addFloorplanRoom(container, d, 0.5, 0.5, false); }
				}, _('Add Room')) : '';
				var fpGrpCnt = isFloorplan ? api.getFloorplanGroups(activePlan.id).length : 0;
				var topoMergeBtn = isFloorplan ? E('button', {
					'type': 'button',
					'class': 'zmesh-btn zmesh-btn-sm zmesh-fp-merge-device-btn',
					'title': api.fpText('Merge multiple clients into a single card on the floor plan', '将多个终端在户型图中合并为一个显示单位'),
					'click': function() { self.openFloorplanGroupModal(container, d, null); }
				}, [ fpGrpCnt > 0 ? api.fpText('Merge Clients (%d)', '合并终端 (%d)').format(fpGrpCnt) : api.fpText('Merge Clients', '合并终端') ]) : '';
				var topoResetBtn = isFloorplan ? E('button', {
					'type': 'button',
					'class': 'zmesh-btn zmesh-btn-sm zmesh-topo-reset zmesh-fp-auto-btn',
					'title': _('Place all devices automatically into rooms of the selected floor plan'),
					'click': function() {
						floorplan.clearDevicePositions(activePlan.id);
						self.mountContent(container, d);
					}
				}, _('Auto Arrange')) : E('button', {
					'type': 'button',
					'class': 'zmesh-btn zmesh-btn-sm zmesh-topo-reset',
					'title': _('Restore the default automatically arranged layout'),
					'click': function() {
						api.clearTopoPositions(api.getTopoStyle());
						self.mountContent(container, d);
					}
				}, _('Reset Layout'));
				var topoToggleBtn = E('button', {
					'type': 'button',
					'class': 'zmesh-btn zmesh-btn-sm zmesh-btn-topo-toggle',
					'style': 'display:none;',
					'click': function() {
						if (self.topoCustomHeight) {
							self.topoCustomHeight = '';
							self.topoExpanded = false;
						} else {
							self.topoExpanded = !self.topoExpanded;
						}
						self.syncTopoWrapUi(topoWrap, topoSvg, topoToggleBtn, topoWrap.clientWidth || (container ? container.clientWidth : 0));
					}
				}, _('Expand View'));
				var legendItems = [
					[ 'is-root', _('Controller') ],
					[ 'is-online', _('Online node') ],
					[ 'is-offline', _('Offline node') ],
					[ 'is-client', _('Client') ]
				].map(function(it) {
					return E('span', { 'class': 'zmesh-topo-legend-item' }, [
						E('span', { 'class': 'zmesh-legend-dot ' + it[0] }),
						E('span', {}, [ it[1] ])
					]);
				});
				var topoSub = isFloorplan ?
					api.fpText('Drag devices into rooms, or drag a room to rearrange the layout; rooms and devices move independently. Long-press a room for room actions. Positions, room edits, and merged groups are saved on the router.', '可将设备拖入房间，也可拖动房间调整布局，房间与设备互不干扰。长按房间可打开房间操作菜单。户型图、合并分组与设备位置保存在路由器中。') :
					_('Shows each node link type and rate; click any node to inspect ports, LEDs, and connected clients. Drag any node to rearrange; links follow automatically.');
				self.syncTopoWrapUi(topoWrap, topoSvg, topoToggleBtn, container ? container.clientWidth : 0);
				return E('div', { 'class': 'zmesh-card zmesh-topo-card' + (isFloorplan ? ' zmesh-fp-card-mode' : '') }, [
					E('div', { 'class': 'zmesh-head zmesh-topo-head' }, [
						E('div', {}, [
							E('h3', { 'class': 'zmesh-title' }, _('Network Topology')),
							E('div', { 'class': 'zmesh-sub' }, topoSub)
						]),
						E('div', { 'style': 'display:flex;gap:6px;flex-wrap:wrap;align-items:center;justify-content:flex-end;' }, [
							d.l2_ready ? api.pill('accent', _('IEEE 1905.1 Ready')) : '',
							d.lldp_ready ? api.pill('cyan', _('LLDP Neighbor Discovery')) : '',
							topoToggleBtn
						])
					]),
					E('div', { 'class': 'zmesh-topo-toolbar' }, [
						E('div', { 'class': 'zmesh-topo-tools' }, [
							layoutSwitch,
							topoStyleSwitch,
							planBtn,
							topoEditBtn,
							topoAddRoomBtn,
							topoMergeBtn,
							topoResetBtn
						]),
						coverageBar ? coverageBar.node : '',
						E('div', { 'class': 'zmesh-topo-legend' }, legendItems.concat([
							E('span', { 'class': 'zmesh-topo-legend-hint' },
								[ isFloorplan ? _('Drag a device or an empty room area; long-press a room to edit, add or remove rooms.') :
								_('Hover a node to highlight its links; drag to adjust the layout.') ])
						]))
					]),
					mergeActiveNow ? mergedPanelsHost : topoWrap
				]);
			})() : '',
			isEnabled ? self.renderRoamingEngineCard(d, container) : '',
			isEnabled ? self.renderGlobalClientsCard(d, container) : '',

			(isEnabled && neighbors.length) ? E('div', { 'class': 'zmesh-card' }, [
				E('div', { 'class': 'zmesh-head' }, [
					E('div', {}, [
						E('h3', { 'class': 'zmesh-title' }, _('Discovered Unpaired Devices')),
						E('div', { 'class': 'zmesh-sub' }, _('Routers or wired APs detected on the LAN not yet in the Mesh; pair compatible devices by button, or click “Adopt to Topology” to display as a wired AP'))
					])
				]),
				E('div', { 'class': 'zmesh-table-wrap' }, [
					E('table', { 'class': 'zmesh-table' }, [
						E('thead', {}, E('tr', {}, [
							E('th', {}, _('Vendor')),
							E('th', {}, _('Discovery / Port')),
							E('th', {}, _('Device Model')),
							E('th', {}, _('MAC Address')),
							E('th', {}, _('Management IP')),
							E('th', {}, _('Action'))
						])),
						E('tbody', {}, neighbors.map(function(nb) {
							var pLabel = (nb.proto === 'lldp') ? 'LLDP' :
								     (nb.proto === 'rogue-lan' ? _('LAN Port Wiring Conflict') :
								     ((nb.proto === 'l2-generic' || nb.proto === 'wired-dhcp') ? _('Wired Discovery') : 'IEEE 1905.1'));
							var pTone = (nb.proto === 'rogue-lan') ? 'err' :
								    ((nb.proto === 'lldp' || nb.proto === 'l2-generic') ? 'cyan' : 'accent');
							var portInfo = (nb.rx_ifname && nb.rx_ifname !== 'br-lan') ? (' · ' + nb.rx_ifname) : '';
							var canAdopt = (nb.proto !== 'rogue-lan' && nb.al_mac && nb.al_mac.indexOf(':') !== -1);
							return E('tr', {}, [
								E('td', {}, api.pill('muted', nb.vendor || 'IEEE-1905')),
								E('td', {}, api.pill(pTone, pLabel + portInfo)),
								E('td', { 'style': 'white-space:normal;min-width:200px;max-width:360px;' }, [
									E('div', { 'style': 'font-weight:600;' }, [ String(nb.model || '-') ]),
									nb.hint ? E('div', { 'style': 'font-size:11px;opacity:.78;margin-top:2px;white-space:normal;word-break:break-word;line-height:1.45;' }, [ String(nb.hint) ]) : ''
								]),
								E('td', { 'style': 'font-family:var(--zmesh-mono);' }, [ String(nb.al_mac || '-') ]),
								E('td', { 'style': 'font-family:var(--zmesh-mono);' },
									(function(rawIp) {
										var safeUrl = api.formatHostUrl(rawIp, '/');
										return safeUrl ?
											E('a', { 'href': safeUrl, 'target': '_blank', 'rel': 'noopener' }, [ String(rawIp) ]) :
											[ String(rawIp || '-') ];
									})(nb.ip)),
								E('td', {}, canAdopt ? E('button', {
									'type': 'button',
									'class': 'zmesh-btn zmesh-btn-primary',
									'style': 'padding:4px 10px;font-size:12px;',
									'click': function() {
										api.openAgentlessAdoptModal({
											mac: nb.al_mac,
											ip: nb.ip || '',
											vendor: nb.vendor || '',
											model: nb.model || ''
										}, function() {
											self.refresh(container);
										});
									}
								}, _('Adopt to Topology')) : api.pill('err', _('Rewire or Switch to AP Mode')))
							]);
						}))
					])
				])
			]) : ''
		]);
	},

	stopWpsTicker: function() {
		if (typeof window !== 'undefined' && window.__zmeshWpsTick) {
			window.clearInterval(window.__zmeshWpsTick);
			window.__zmeshWpsTick = null;
		}
	},

	startWpsTicker: function(container) {
		var self = this;
		if (typeof window === 'undefined')
			return;
		this.stopWpsTicker();
		if (this.pairRemainLocal <= 0)
			return;
		var tick = function() {
			if (!document.body || !document.body.contains(container)) {
				self.stopWpsTicker();
				if (self.topoResizeObserver) {
					self.topoResizeObserver.disconnect();
					self.topoResizeObserver = null;
				}
				return;
			}
			if (self.pairRemainLocal > 0) {
				self.pairRemainLocal--;
				var el = container.querySelector('#zmesh-wps-rem');
				if (el)
					el.textContent = String(self.pairRemainLocal);
			}
			if (self.pairRemainLocal <= 0)
				self.stopWpsTicker();
		};
		window.__zmeshWpsTick = window.setInterval(tick, 1000);
	},

	refresh: function(container) {
		if (typeof document !== 'undefined' && document.body && container && !document.body.contains(container)) {
			if (this.topoResizeObserver) {
				this.topoResizeObserver.disconnect();
				this.topoResizeObserver = null;
			}
			return Promise.resolve();
		}
		if (this.busy || this._refreshInFlight || api.isTopoDragging() || (Date.now() - this.topoLastResizeAt) < 1200)
			return Promise.resolve();
		if (typeof document !== 'undefined' && document.hidden)
			return Promise.resolve();
		var self = this;
		var seq = ++this.refreshSeq;
		this._refreshInFlight = true;
		var now = Date.now();
		/* Poll reads cached topology store (force at most once per 30s) and
		 * refreshes static AC overview on a 30s TTL instead of every 5s. */
		if (!this._lastTopoStoreForceTs)
			this._lastTopoStoreForceTs = now - 30000;
		var forceStore = (now - this._lastTopoStoreForceTs) >= 30000;
		if (forceStore)
			this._lastTopoStoreForceTs = now;
		var acStale = !this._lastAcOverviewTs || (now - this._lastAcOverviewTs) >= 30000;
		var acP = acStale ? L.resolveDefault(api.getAcOverview(), null) : Promise.resolve(this._acOverviewCache);
		var p = Promise.all([
			api.getDashboard(),
			acP,
			L.resolveDefault(api.ensureTopoStore(forceStore), null)
		]).then(function(res) {
			var d = res[0] || {};
			if (res[1] && typeof res[1] === 'object') {
				d.ac_overview = res[1];
				self._acOverviewCache = res[1];
			} else if (self._acOverviewCache && typeof self._acOverviewCache === 'object') {
				d.ac_overview = self._acOverviewCache;
			}
			if (acStale)
				self._lastAcOverviewTs = Date.now();
			if (seq === self.refreshSeq && !self.busy && !api.isTopoDragging() && (Date.now() - self.topoLastResizeAt) >= 1200) {
				var digest = dashboardDigest(d);
				if (digest && digest === self.lastDigest)
					return;
				self.mountContent(container, d, digest);
			}
		});
		return p.then(function(v) { self._refreshInFlight = false; return v; }, function(e) { self._refreshInFlight = false; throw e; });
	},

	render: function(data) {
		var container = E('div');
		var self = this;
		this.mountContent(container, data);
		poll.add(function() { return self.refresh(container); }, 5);

		return container;
	},

	handleSaveApply: null,
	handleSave: null,
	handleReset: null,

	_zmeshTest: {
		buildFloorMergePanelData: buildFloorMergePanelData,
		renderFloorMergePanelSvg: renderFloorMergePanelSvg,
		buildFloorCoverageInputs: buildFloorCoverageInputs,
		buildCrossFloorSourceAttrs: buildCrossFloorSourceAttrs,
		renderCoverageBar: renderCoverageBar,
		dashboardDigest: dashboardDigest
	}
});
