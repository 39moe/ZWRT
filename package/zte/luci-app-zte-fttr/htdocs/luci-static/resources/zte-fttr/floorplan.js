'use strict';
'require baseclass';
'require zte-fttr.api as api';

/*
 * Floor-plan view for the FTTR downlink.
 *
 * The floor plan itself (templates, room edits, custom image, saved node
 * positions) is owned by the zmesh floor-plan module, so this file only
 * renders a plan plus the optical master and its slave ONUs on top of it.
 * When zmesh is not installed the caller keeps its plain topology card.
 */

var MAX_DATA_URL_LEN = 2500000;

function svgEl(tag, attrs, children) {
	var node = document.createElementNS('http://www.w3.org/2000/svg', tag);
	Object.keys(attrs || {}).forEach(function(k) {
		if (attrs[k] !== null && attrs[k] !== undefined)
			node.setAttribute(k, String(attrs[k]));
	});
	(children || []).forEach(function(c) {
		if (c)
			node.appendChild(c);
	});
	return node;
}

function el(tag, cls, text) {
	var node = document.createElement(tag);
	if (cls)
		node.className = cls;
	if (text !== undefined && text !== null)
		node.textContent = String(text);
	return node;
}

function clamp01(v) {
	var n = Number(v);
	if (!isFinite(n))
		return 0.5;
	return Math.min(1, Math.max(0, n));
}

function safeImageUrl(url) {
	var s = String(url || '');
	if (!s || s.length > MAX_DATA_URL_LEN)
		return '';
	if (!/^data:image\/(png|jpeg|jpg|webp|gif);base64,[A-Za-z0-9+/=\s]+$/.test(s))
		return '';
	return s;
}

function deviceList(data) {
	var up = (data && data.upstream_pon) || {};
	var onus = (data && Array.isArray(data.onus)) ? data.onus : [];
	var list = [{
		key: 'fttr:master',
		kind: 'master',
		title: '主光猫',
		sub: String(up.mode || 'GPON').toUpperCase() + ' · ' + (up.online ? '在线' : '未就绪'),
		offline: !up.online,
		onu: null
	}];
	onus.forEach(function(o) {
		var sn = String(o && o.sn || '').trim();
		if (!sn)
			return;
		var online = !!(o.online && !o.blocked);
		var sub = online ? ('在线 · ' + api.fmtDbm(o.onu_rx_dbm)) :
			(o.blocked ? '已阻断' : (api.offlineText(o.offline_reason) || '离线'));
		list.push({
			key: 'fttr:onu:' + sn,
			kind: 'onu',
			title: String(o.display_name || o.alias || sn),
			sub: sub,
			offline: !online,
			onu: o
		});
	});
	return list;
}

function resolvePositions(floorplan, plan, devices) {
	var stored = {};
	try {
		stored = floorplan.getDevicePositions(plan.id) || {};
	} catch (e) {
		stored = {};
	}
	var centers = [];
	try {
		centers = floorplan.suggestRouterCenters(plan, devices.length) || [];
	} catch (e) {
		centers = [];
	}
	var out = {};
	devices.forEach(function(d, i) {
		var p = stored[d.key];
		if (!p || !isFinite(Number(p.x)) || !isFinite(Number(p.y)))
			p = centers[i] || { x: 0.5, y: 0.5 };
		out[d.key] = { x: clamp01(p.x), y: clamp01(p.y) };
	});
	return out;
}

function buildPlanLayer(fp, plan, width, height) {
	var layer = el('div', 'zfttr-fp-layer');
	var imgUrl = plan.kind === 'custom' ? safeImageUrl(plan.dataUrl) : '';
	if (imgUrl) {
		var img = el('img', 'zfttr-fp-img');
		img.src = imgUrl;
		img.alt = '';
		img.draggable = false;
		layer.appendChild(img);
		return layer;
	}
	var rooms = Array.isArray(plan.rooms) ? plan.rooms : [];
	if (!rooms.length) {
		layer.appendChild(el('div', 'zfttr-fp-hint', '当前户型没有可用的房间轮廓，请在 zmesh 户型图中选择或编辑户型'));
		return layer;
	}
	var svg = svgEl('svg', {
		'class': 'zfttr-fp-plan',
		'viewBox': '0 0 ' + width + ' ' + height,
		'preserveAspectRatio': 'none',
		'aria-hidden': 'true'
	});
	var labelEls = [];
	rooms.forEach(function(r) {
		var x = Number(r.x) || 0, y = Number(r.y) || 0;
		var w = Number(r.w) || 0, h = Number(r.h) || 0;
		if (w <= 0 || h <= 0)
			return;
		svg.appendChild(svgEl('rect', {
			'class': 'zfttr-fp-room',
			'x': x, 'y': y, 'width': w, 'height': h, 'rx': 6
		}));
		labelEls.push({ x: x, y: y, w: w, h: h, label: roomLabel(fp, r) });
	});
	layer.appendChild(svg);
	labelEls.forEach(function(l) {
		var span = el('span', 'zfttr-fp-roomlabel', l.label);
		span.style.left = ((l.x + l.w / 2) / width * 100).toFixed(2) + '%';
		span.style.top = ((l.y + 12) / height * 100).toFixed(2) + '%';
		layer.appendChild(span);
	});
	return layer;
}

function roomLabel(fp, r) {
	var name = '';
	try {
		name = fp.roomDisplayName ? fp.roomDisplayName(r) : '';
	} catch (e) {
		name = '';
	}
	return String(name || (r && r.name) || '').trim();
}

function renderCard(ctx) {
	var fp = ctx && ctx.floorplan;
	if (!fp || typeof fp.getActivePlan !== 'function')
		return null;
	var plan;
	try {
		plan = fp.getActivePlan();
	} catch (e) {
		return null;
	}
	if (!plan || !plan.id)
		return null;

	var width = Number(plan.width) > 0 ? Number(plan.width) : 1000;
	var height = Number(plan.height) > 0 ? Number(plan.height) : 680;
	var data = ctx.data || {};
	var devices = deviceList(data);
	var pos = resolvePositions(fp, plan, devices);

	var card = el('div', 'zfttr-card zfttr-fp-card');
	var head = el('div', 'zfttr-head');
	var titleWrap = el('div');
	titleWrap.appendChild(el('h3', 'zfttr-title', '全光组网户型图'));
	var sub = el('div', 'zfttr-sub', '户型与房间沿用 zmesh 户型图；拖动节点可调整位置，点击从光猫查看详情');
	titleWrap.appendChild(sub);
	head.appendChild(titleWrap);

	var headActions = el('div', 'zfttr-actions');
	var onlineCount = devices.filter(function(d) { return !d.offline; }).length - 1;
	headActions.appendChild(el('span', 'zfttr-pill zfttr-pill-muted',
		'户型：' + String(plan.name || plan.id)));
	headActions.appendChild(el('span', 'zfttr-pill zfttr-pill-muted',
		'在线从光猫 ' + (onlineCount > 0 ? onlineCount : 0) + ' / ' + (devices.length - 1)));
	var edit = el('a', 'zfttr-btn', '调整户型');
	edit.href = L.url('admin/network/zmesh/overview');
	headActions.appendChild(edit);
	head.appendChild(headActions);
	card.appendChild(head);

	var stage = el('div', 'zfttr-fp-stage');
	stage.style.aspectRatio = width + ' / ' + height;
	stage.appendChild(buildPlanLayer(fp, plan, width, height));

	var links = svgEl('svg', {
		'class': 'zfttr-fp-links',
		'viewBox': '0 0 100 100',
		'preserveAspectRatio': 'none',
		'aria-hidden': 'true'
	});
	stage.appendChild(links);

	var masterKey = 'fttr:master';
	var nodeEls = {};
	devices.forEach(function(d) {
		var node = el('button', 'zfttr-fp-node' + (d.offline ? ' is-offline' : '') + (d.kind === 'master' ? ' is-master' : ''), null);
		node.type = 'button';
		node.setAttribute('data-key', d.key);
		node.setAttribute('title', d.title + ' · ' + d.sub);
		node.appendChild(el('span', 'zfttr-fp-node-name', d.title));
		node.appendChild(el('span', 'zfttr-fp-node-sub', d.sub));
		node.style.left = (pos[d.key].x * 100).toFixed(2) + '%';
		node.style.top = (pos[d.key].y * 100).toFixed(2) + '%';
		stage.appendChild(node);
		nodeEls[d.key] = node;
	});

	function drawLinks() {
		while (links.firstChild)
			links.removeChild(links.firstChild);
		var m = pos[masterKey];
		devices.forEach(function(d) {
			if (d.kind !== 'onu')
				return;
			var p = pos[d.key];
			if (!p || !m)
				return;
			links.appendChild(svgEl('line', {
				'class': 'zfttr-fp-link' + (d.offline ? ' is-offline' : ''),
				'x1': (m.x * 100).toFixed(2), 'y1': (m.y * 100).toFixed(2),
				'x2': (p.x * 100).toFixed(2), 'y2': (p.y * 100).toFixed(2),
				'vector-effect': 'non-scaling-stroke'
			}));
		});
	}
	drawLinks();

	var savePositions = function() {
		var map = {};
		devices.forEach(function(d) { map[d.key] = { x: pos[d.key].x, y: pos[d.key].y }; });
		try {
			fp.saveDevicePositions(map, plan.id);
		} catch (e) {}
	};

	var drag = null;
	var suppressedKey = null;
	function pctFromEvent(ev) {
		var rect = stage.getBoundingClientRect();
		if (!rect.width || !rect.height)
			return { x: 0.5, y: 0.5 };
		return {
			x: clamp01((ev.clientX - rect.left) / rect.width),
			y: clamp01((ev.clientY - rect.top) / rect.height)
		};
	}
	function onMove(ev) {
		if (!drag)
			return;
		if (!drag.moved && Math.abs(ev.clientX - drag.startX) < 4 && Math.abs(ev.clientY - drag.startY) < 4)
			return;
		drag.moved = true;
		var p = pctFromEvent(ev);
		pos[drag.key] = p;
		var node = nodeEls[drag.key];
		node.style.left = (p.x * 100).toFixed(2) + '%';
		node.style.top = (p.y * 100).toFixed(2) + '%';
		drawLinks();
		if (ev.cancelable)
			ev.preventDefault();
	}
	function onUp() {
		if (!drag)
			return;
		var cur = drag;
		drag = null;
		window.removeEventListener('pointermove', onMove);
		window.removeEventListener('pointerup', onUp);
		window.removeEventListener('pointercancel', onUp);
		if (ctx.onDragChange)
			ctx.onDragChange(false);
		var node = nodeEls[cur.key];
		if (node)
			node.classList.remove('is-dragging');
		if (cur.moved) {
			suppressedKey = cur.key;
			window.setTimeout(function() {
				if (suppressedKey === cur.key)
					suppressedKey = null;
			}, 0);
			savePositions();
		}
	}

	Object.keys(nodeEls).forEach(function(key) {
		var node = nodeEls[key];
		node.addEventListener('pointerdown', function(ev) {
			if (ev.button !== undefined && ev.button !== 0)
				return;
			drag = { key: key, startX: ev.clientX, startY: ev.clientY, moved: false };
			node.classList.add('is-dragging');
			if (ctx.onDragChange)
				ctx.onDragChange(true);
			window.addEventListener('pointermove', onMove, { passive: false });
			window.addEventListener('pointerup', onUp);
			window.addEventListener('pointercancel', onUp);
			if (ev.cancelable)
				ev.preventDefault();
		});
		node.addEventListener('click', function(ev) {
			ev.preventDefault();
			if (suppressedKey === key) {
				suppressedKey = null;
				return;
			}
			var dev = devices.filter(function(d) { return d.key === key; })[0];
			if (dev && dev.onu && ctx.openOnu)
				ctx.openOnu(dev.onu);
		});
	});

	var scroll = el('div', 'zfttr-fp-scroll');
	scroll.appendChild(stage);
	card.appendChild(scroll);
	return card;
}

return baseclass.extend({
	renderCard: renderCard
});
