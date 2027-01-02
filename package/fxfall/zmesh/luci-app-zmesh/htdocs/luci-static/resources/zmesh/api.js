// SPDX-License-Identifier: GPL-2.0-only
'use strict';
'require baseclass';
'require form';
'require rpc';
'require uci';
'require ui';
'require zmesh.floorplan as floorplan';

var SVG_NS = 'http://www.w3.org/2000/svg';
var XLINK_NS = 'http://www.w3.org/1999/xlink';
var CSS_ID = 'zmesh-css-v29';
/* SVG drop-shadow filters are expensive per paint on embedded CPUs; only
 * enable them for small topologies where the visual gain outweighs paint cost. */
var SHADOW_NODE_LIMIT = 8;
var fpMod = (typeof floorplan !== 'undefined' && floorplan) ? floorplan : {
	getLayoutMode: function() { return 'topology'; },
	setLayoutMode: function() {}
};
/* Coverage overlay is an optional async enhancement: a missing or broken
 * zmesh.coverage / zmesh.signal_ie module must never break the main page. */
var coverage = null;
var coveragePromise = null;
function loadCoverage() {
	if (coverage)
		return Promise.resolve(coverage);
	if (coveragePromise)
		return coveragePromise;
	if (typeof L === 'undefined' || !L || typeof L.require !== 'function')
		return Promise.resolve(null);
	coveragePromise = L.require('zmesh.coverage').then(function(mod) {
		coverage = mod || null;
		return coverage;
	}).catch(function() {
		coveragePromise = null;
		return null;
	});
	return coveragePromise;
}
function refreshCoverage(svg, plan, list, placements) {
	if (!svg || svg.isConnected === false || (!coverage && !(fpMod.coverageEnabled && fpMod.coverageEnabled())))
		return Promise.resolve(false);
	/* LuCI copies baseclass members when defining the class. Use the module
	 * returned by the loader, not an accessor evaluated before it loaded. */
	return loadCoverage().then(function(mod) {
		if (!mod || typeof mod.refreshSvg !== 'function' || svg.isConnected === false)
			return false;
		mod.refreshSvg(svg, plan, list, placements);
		return !!svg._zmeshCoverage;
	});
}
var ouiPromise = null;
var i18nPromise = null;

var FALLBACK_ROUTER_SVG = 'data:image/svg+xml;charset=utf-8,' + encodeURIComponent(
	'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 24 24" fill="none" stroke="#2563eb" stroke-width="1.7" stroke-linecap="round" stroke-linejoin="round">' +
	'<rect x="2.5" y="13" width="19" height="7" rx="2"/>' +
	'<path d="M6.5 16.5h.01M10 16.5h.01M14.5 16.5h3.5M6.5 13V7.5M17.5 13V7.5"/>' +
	'<path d="M9.5 6.8a4 4 0 0 1 5 0M7.5 4.5a7 7 0 0 1 9 0"/></svg>'
);
var FALLBACK_CLIENT_SVG = 'data:image/svg+xml;charset=utf-8,' + encodeURIComponent(
	'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 24 24" fill="none" stroke="#64748b" stroke-width="1.6" stroke-linecap="round" stroke-linejoin="round">' +
	'<rect x="1.5" y="4" width="14" height="11" rx="1.5"/>' +
	'<path d="M8.5 15v4m-4 0h8M2 12h13"/>' +
	'<rect x="18" y="3" width="4.5" height="17" rx="1"/>' +
	'<path d="M19.7 6h1.1m-1.1 3h1.1m-.55 7.5h.01"/></svg>'
);

function ouiIconUrl(file) {
	return L.resource('oui', file);
}

function meshIconUrl(file) {
	return L.resource('zmesh', file);
}

function ensureI18n() {
	if (typeof window === 'undefined' || typeof document === 'undefined')
		return Promise.resolve();
	var lang = (typeof L !== 'undefined' && L && L.env && L.env.lang) ? String(L.env.lang) : 'en';
	if (!/^[a-zA-Z]{2,3}(-[a-zA-Z]{2,4})?$/.test(lang))
		lang = 'en';
	if (!lang || lang === 'en' || _('Mesh Network Overview') !== 'Mesh Network Overview')
		return Promise.resolve();
	if (!i18nPromise) {
		i18nPromise = new Promise(function(resolve) {
			var script = document.createElement('script');
			script.src = L.url('admin/translations', lang) + '?zmesh=10&v=1.1.0-r41';
			script.onload = function() {
				try {
					var links = document.querySelectorAll('.tabs a, #tabmenu a, .nav a');
					Array.from(links).forEach(function(a) {
						var txt = (a.textContent || '').trim();
						if (txt && _(txt) !== txt)
							a.textContent = _(txt);
					});
				} catch (e) {}
				resolve();
			};
			script.onerror = function() { resolve(); };
			document.head.appendChild(script);
		});
	}
	return i18nPromise;
}

function ensureOUI() {
	if (typeof window === 'undefined' || typeof document === 'undefined')
		return Promise.resolve(null);
	if (window.luciOUI && (typeof window.luciOUI.resolve === 'function' || typeof window.luciOUI.decorate === 'function'))
		return Promise.resolve(window.luciOUI);
	if (!ouiPromise) {
		ouiPromise = Promise.all([
			L.resolveDefault(uci.load('oui'), null),
			new Promise(function(resolve) {
				if (window.luciOUI) {
					resolve(window.luciOUI);
					return;
				}
				var script = document.createElement('script');
				script.src = L.resource('oui', 'oui.js') + '?v=11';
				script.onload = function() { resolve(window.luciOUI || null); };
				script.onerror = function() { resolve(null); };
				document.head.appendChild(script);
			})
		]).then(function(res) {
			var oui = res[1];
			if (oui && typeof oui.setDevices === 'function') {
				try {
					oui.setDevices(uci.sections('oui', 'device'));
				} catch (e) {}
			}
			return oui;
		});
	}
	return ouiPromise;
}

var SAFE_SVG_HREF_FALLBACK = /^(?:\/(?:[^/\\"'<>\s\x00-\x1f][^\\"'<>\s\x00-\x1f]*)?|data:image\/(?:png|jpe?g|webp|gif);base64,[A-Za-z0-9+/=]+)$/i;
var SAFE_SVG_TAG_RE = /^[a-zA-Z][a-zA-Z0-9:_-]*$/;
var SAFE_SVG_ATTR_RE = /^[a-zA-Z][a-zA-Z0-9:_-]*$/;

function safeSvgHref(v) {
	var s = String(v == null ? '' : v);
	if (fpMod && typeof fpMod.safeSvgHref === 'function') {
		var r = fpMod.safeSvgHref(s);
		if (typeof r === 'string')
			return r;
	}
	return SAFE_SVG_HREF_FALLBACK.test(s) ? s : '';
}

/* Strip control, bidi-override and zero-width characters from UI-carried text.
 * Combined with array-wrapped E() children this keeps device/user labels as
 * plain text even when the backend or localStorage has been tampered with. */
function cleanUiText(v, maxLen) {
	var s = String(v == null ? '' : v)
		.replace(/[\u0000-\u001f\u007f\u200b-\u200f\u202a-\u202e\u2066-\u2069\ufeff]/g, '')
		.trim();
	return maxLen > 0 ? s.slice(0, maxLen) : s;
}

function safeMac(v) {
	var s = cleanUiText(v, 17).toLowerCase();
	return /^[0-9a-f]{2}(:[0-9a-f]{2}){5}$/.test(s) ? s : '';
}

/* Keep daemon stderr, filesystem paths and stack traces out of the UI.
 * Localised backend error messages pass through unchanged; details are logged
 * to the browser console for debugging. */
function safeErrorText(err, fallback) {
	var msg = (err && err.message) ? String(err.message) : (typeof err === 'string' ? String(err) : '');
	var generic = fallback || _('Operation failed. Please try again.');
	if (!msg)
		return generic;
	if (msg.length > 320 || /(\/(?:etc|tmp|usr|var|root|www|proc|sys|run|lib|sbin|bin)\/|No such file|Permission denied|\bHTTP\s+\d{3}\b|\bat\s+\S+\s*\(|\buci:\b|\bssh:)/i.test(msg)) {
		try { console.warn('[zmesh] suppressed error detail:', err); } catch (e) {}
		return generic;
	}
	return cleanUiText(msg, 320);
}

/* Built-in geometric fallback icons are module constants, not user input;
 * browsers never run scripts inside <image> SVG data URLs anyway. Keep them
 * usable while still filtering arbitrary external data URLs via safeSvgHref. */
function isBuiltinFallbackIcon(v) {
	return !!v && (v === FALLBACK_ROUTER_SVG || v === FALLBACK_CLIENT_SVG || v === FALLBACK_GROUP_SVG);
}

function setSvgImageHref(imgEl, src, fallbackSrc) {
	if (!isBuiltinFallbackIcon(src))
		src = safeSvgHref(src);
	if (fallbackSrc)
		fallbackSrc = isBuiltinFallbackIcon(fallbackSrc) ? fallbackSrc : safeSvgHref(fallbackSrc);
	if (!src && fallbackSrc)
		src = fallbackSrc;
	if (!imgEl || !src)
		return;
	if (fallbackSrc) {
		imgEl._zmeshFallback = fallbackSrc;
		if (!imgEl._zmeshErrBound) {
			imgEl._zmeshErrBound = true;
			imgEl.addEventListener('error', function() {
				var fb = imgEl._zmeshFallback;
				if (!fb || imgEl.getAttribute('href') === fb)
					return;
				imgEl.setAttribute('href', fb);
				try {
					imgEl.setAttributeNS(XLINK_NS, 'xlink:href', fb);
				} catch (e) {}
			});
		}
	}
	imgEl.setAttribute('href', src);
	try {
		imgEl.setAttributeNS(XLINK_NS, 'xlink:href', src);
	} catch (e) {}
}

function normalizeResolvedSvgSrc(src) {
	if (!src || typeof src !== 'string')
		return '';
	if (/\/router\.svg(?:$|\?)/.test(src))
		return meshIconUrl('router.svg');
	return src;
}

function resolveRouterInitialIcon(n) {
	var hay = String((n.proto || '') + ' ' + (n.vendor || '') + ' ' + (n.oem_name || '') + ' ' + (n.model || '')).toLowerCase();
	var vendorMap = [
		[ /zte|sr1010|sr7015|g7615|f7615|g7715/, 'zte.svg' ],
		[ /tp-?link|tplink|tl-|archer|deco/, 'tplink.svg' ],
		[ /xiaomi|miwifi|redmi/, 'xiaomi.svg' ],
		[ /huawei/, 'huawei.svg' ],
		[ /honor/, 'honor.svg' ],
		[ /asus|zenwifi|aimesh/, 'asus.svg' ],
		[ /netgear/, 'netgear.svg' ],
		[ /linksys/, 'linksys.svg' ],
		[ /ubiquiti|unifi/, 'ubiquiti.svg' ],
		[ /nokia/, 'nokia.svg' ]
	];
	for (var i = 0; i < vendorMap.length; i++) {
		if (vendorMap[i][0].test(hay))
			return { src: ouiIconUrl(vendorMap[i][1]), fallback: FALLBACK_ROUTER_SVG };
	}
	return { src: meshIconUrl('router.svg'), fallback: FALLBACK_ROUTER_SVG };
}

function resolveSvgViaOUI(oui, entry) {
	if (!oui || !entry || !entry.mac)
		return;
	var isRouter = !!(entry.opts && entry.opts.isRouter);
	var fallback = entry.fallback || (isRouter ? FALLBACK_ROUTER_SVG : FALLBACK_CLIENT_SVG);

	if (typeof oui.resolve === 'function') {
		oui.resolve(entry.mac, entry.opts).then(function(res) {
			if (!res || !res.src)
				return;
			var src = normalizeResolvedSvgSrc(res.src);
			if (isRouter && !res.override && (/\/(?:router|computer|phone|mobile|tablet|laptop|desktop|tv|iot|generic|unknown)\.svg(?:$|\?)/.test(src)))
				return;
			setSvgImageHref(entry.el, src, fallback);
		});
		return;
	}

	if (typeof oui.decorate !== 'function' || typeof document === 'undefined')
		return;

	var probe = document.createElement('div');
	try {
		oui.decorate(probe, entry.mac, false);
	} catch (e) {
		return;
	}
	var pImg = probe.querySelector('img');
	if (!pImg)
		return;

	function applySrc() {
		var raw = pImg.getAttribute('src') || pImg.src || '';
		if (!raw)
			return false;
		var isGeneric = /\/(?:router|computer|phone|mobile|tablet|laptop|desktop|tv|iot|generic|unknown)\.svg(?:$|\?)/.test(raw);
		if (isRouter && isGeneric)
			return false;
		var src = normalizeResolvedSvgSrc(raw);
		setSvgImageHref(entry.el, src, fallback);
		return !isGeneric;
	}

	if (applySrc())
		return;

	if (typeof MutationObserver === 'function') {
		var obs = new MutationObserver(function() {
			if (applySrc()) {
				obs.disconnect();
				clearTimeout(timer);
			}
		});
		obs.observe(pImg, { attributes: true, attributeFilter: [ 'src' ] });
		var timer = setTimeout(function() {
			obs.disconnect();
		}, 5000);
	}
}

function decorateOUI(el, mac, opts) {
	if (!el)
		return;
	ensureOUI().then(function(oui) {
		if (oui && typeof oui.decorate === 'function')
			oui.decorate(el, mac, opts || false);
	});
}

var callGetDashboard = rpc.declare({
	object: 'luci.zmesh',
	method: 'get_dashboard',
	expect: { '': {} }
});

var callGetConfig = rpc.declare({
	object: 'luci.zmesh',
	method: 'get_config',
	expect: { '': {} }
});

var callGetRoamStatus = rpc.declare({
	object: 'luci.zmesh',
	method: 'get_roam_status',
	expect: { '': {} }
});

var callGetDiag = rpc.declare({
	object: 'luci.zmesh',
	method: 'get_diag',
	expect: { '': {} }
});

var callSaveQuick = rpc.declare({
	object: 'luci.zmesh',
	method: 'save_quick',
	params: [ 'payload' ],
	expect: { '': {} }
});

var callSaveNodeOverride = rpc.declare({
	object: 'luci.zmesh',
	method: 'save_node_override',
	params: [ 'payload' ],
	expect: { '': {} }
});

var callSaveAdvanced = rpc.declare({
	object: 'luci.zmesh',
	method: 'save_advanced',
	params: [ 'payload' ],
	expect: { '': {} }
});

var callMeshAction = rpc.declare({
	object: 'luci.zmesh',
	method: 'mesh_action',
	params: [ 'payload' ],
	expect: { '': {} }
});

var callRejoin = rpc.declare({
	object: 'luci.zmesh',
	method: 'rejoin',
	expect: { '': {} }
});

var callClientAction = rpc.declare({
	object: 'luci.zmesh',
	method: 'client_action',
	params: [ 'payload' ],
	expect: { '': {} }
});

var callNodeUpgrade = rpc.declare({
	object: 'luci.zmesh',
	method: 'node_upgrade',
	params: [ 'payload' ],
	expect: { '': {} }
});

var callUpgradeStatus = rpc.declare({
	object: 'luci.zmesh',
	method: 'upgrade_status',
	expect: { '': {} }
});

var callGetAcOverview = rpc.declare({
	object: 'luci.zmesh',
	method: 'get_ac_overview',
	expect: { '': {} }
});

var callSaveAcProfile = rpc.declare({
	object: 'luci.zmesh',
	method: 'save_ac_profile',
	params: [ 'payload' ],
	expect: { '': {} }
});

var callDeleteAcProfile = rpc.declare({
	object: 'luci.zmesh',
	method: 'delete_ac_profile',
	params: [ 'payload' ],
	expect: { '': {} }
});

var callSaveAcGroup = rpc.declare({
	object: 'luci.zmesh',
	method: 'save_ac_group',
	params: [ 'payload' ],
	expect: { '': {} }
});

var callDeleteAcGroup = rpc.declare({
	object: 'luci.zmesh',
	method: 'delete_ac_group',
	params: [ 'payload' ],
	expect: { '': {} }
});

var callSaveAcNode = rpc.declare({
	object: 'luci.zmesh',
	method: 'save_ac_node',
	params: [ 'payload' ],
	expect: { '': {} }
});

var callDeleteAcNode = rpc.declare({
	object: 'luci.zmesh',
	method: 'delete_ac_node',
	params: [ 'payload' ],
	expect: { '': {} }
});

var callAcReconcile = rpc.declare({
	object: 'luci.zmesh',
	method: 'ac_reconcile',
	params: [ 'payload' ],
	expect: { '': {} }
});

var callAcRrmPlan = rpc.declare({
	object: 'luci.zmesh',
	method: 'ac_rrm_plan',
	params: [ 'payload' ],
	expect: { '': {} }
});

var callAcPoeAction = rpc.declare({
	object: 'luci.zmesh',
	method: 'ac_poe_action',
	params: [ 'payload' ],
	expect: { '': {} }
});

var callAcWidsAck = rpc.declare({
	object: 'luci.zmesh',
	method: 'ac_wids_ack',
	params: [ 'payload' ],
	expect: { '': {} }
});

var callGetTopologyStore = rpc.declare({
	object: 'luci.zmesh',
	method: 'get_topology_store',
	expect: { '': {} }
});

var callSaveTopologyStore = rpc.declare({
	object: 'luci.zmesh',
	method: 'save_topology_store',
	params: [ 'payload' ],
	expect: { '': {} }
});

if (typeof fpMod.setPersistHandler === 'function') {
	fpMod.setPersistHandler(function(patch) {
		return callSaveTopologyStore(patch);
	});
}

var callSaveAcGuard = rpc.declare({
	object: 'luci.zmesh',
	method: 'save_ac_guard',
	params: [ 'payload' ],
	expect: { '': {} }
});

var AC_DOM_SHORT = {
	vap_plan: 'VAP',
	radio_phy: 'PHY',
	port_vlan: 'VLAN',
	qos_limit: 'QoS',
	mac_acl: 'ACL',
	ft_11r: '11r'
};

function renderDomainBadges(domains) {
	if (!Array.isArray(domains) || !domains.length)
		return '';
	return E('div', { 'class': 'zmesh-dom-strip' }, domains.map(function(d) {
		var st = String((d && d.state) || 'pending').toLowerCase();
		var cls = 'zmesh-dom-chip is-' + (st === 'applied' || st === 'clamped' || st === 'rejected' ? st : 'pending');
		var code = String((d && d.domain) || '');
		var lbl = AC_DOM_SHORT[code] || code.toUpperCase();
		var det = (d && d.detail) ? (' · ' + String(d.detail)) : '';
		return E('span', {
			'class': cls,
			'title': lbl + ': ' + st.toUpperCase() + det
		}, [ lbl + ' ' + (st === 'applied' ? '✓' : (st === 'clamped' ? '≈' : (st === 'rejected' ? '✕' : '…'))) ]);
	}));
}

function ensureCss() {
	if (typeof document === 'undefined' || document.getElementById(CSS_ID))
		return;
	var link = document.createElement('link');
	link.id = CSS_ID;
	link.rel = 'stylesheet';
	link.href = L.resource('zmesh/zmesh.css') + '?v=1.1.0-r41';
	document.head.appendChild(link);
}

function svgEl(tag, attrs, children) {
	if (!SAFE_SVG_TAG_RE.test(String(tag || '')))
		return null;
	var el = document.createElementNS(SVG_NS, String(tag));
	Object.keys(attrs || {}).forEach(function(k) {
		if (attrs[k] === null || attrs[k] === undefined || !SAFE_SVG_ATTR_RE.test(k) || /^on/i.test(k))
			return;
		var s = String(attrs[k]);
		if ((k === 'href' || k === 'xlink:href') && !isBuiltinFallbackIcon(s) && !safeSvgHref(s))
			return;
		el.setAttribute(k, s);
	});
	(children || []).forEach(function(c) {
		if (typeof c === 'string')
			el.appendChild(document.createTextNode(c));
		else if (c)
			el.appendChild(c);
	});
	return el;
}

function pill(tone, text) {
	return E('span', { 'class': 'zmesh-pill zmesh-pill-' + tone }, [ String(text == null ? '' : text) ]);
}

function ftRuntimePill(re, showMdid) {
	if (re.effective_11r === true) {
		var domain = showMdid && re.mdid ? ' · MDID ' + String(re.mdid).toUpperCase() : '';
		return pill('ok', _('Runtime 802.11r: Active') + domain);
	}
	if (re.effective_11r === false)
		return pill('muted', _('Runtime 802.11r: Disabled'));
	if (re.ft_block_reason === 'mixed')
		return pill('warn', _('Runtime 802.11r: Partially active'));
	return pill('muted', _('Runtime 802.11r: Unknown'));
}

function formatHostUrl(ip, path) {
	var s = String(ip || '').trim();
	if (!s || s === '0.0.0.0' || s === '::' || s === 'DHCP' || s.indexOf('L2-') === 0)
		return '';
	var proto = (typeof window !== 'undefined' && window.location && window.location.protocol === 'https:') ? 'https://' : 'http://';
	var suffix = path || '/cgi-bin/luci/admin/network/zmesh';
	if (/^(?:[0-9]{1,3}\.){3}[0-9]{1,3}$/.test(s)) {
		var parts = s.split('.');
		for (var i = 0; i < 4; i++) {
			if (Number(parts[i]) > 255)
				return '';
		}
		return proto + s + suffix;
	}
	if (/^[0-9a-fA-F:]+$/.test(s) && s.indexOf(':') >= 0)
		return proto + '[' + s + ']' + suffix;
	return '';
}

function formatControllerUrl(ip) {
	return formatHostUrl(ip, '/cgi-bin/luci/admin/network/zmesh');
}

function roleLabel(role) {
	if (role === 'master')
		return _('Wired Controller');
	if (role === 'controller' || role === 'main')
		return _('Controller');
	if (role === 'agent' || role === 'slave')
		return _('Agent');
	if (role === 'unconfigured')
		return _('Unconfigured');
	return role || _('Controller');
}

function archLabel(arch) {
	var map = {
		'zmesh_hybrid': _('Hybrid Mode'),
		'zwrt_hybrid': _('Hybrid Mode'),
		'zte_oem_1905': _('ZTE Mesh Compatible'),
		'easymesh_std': _('Standard EasyMesh'),
		'openwrt_batman': 'B.A.T.M.A.N. Advanced',
		'openwrt_roam': _('usteer / DAWN Sync')
	};
	return map[arch] || _('Hybrid Mode');
}

function isOemStockProto(proto) {
	return (proto === 'zte-1905' || proto === 'tplink-easymesh' ||
		proto === 'aimesh' || proto === 'ext-ap' || proto === 'easymesh');
}

function protoTag(node) {
	if (node.proto === 'aimesh')
		return _('QMesh / AiMesh');
	if (node.proto === 'owrt-ubus' || node.proto === 'owrt_ubus')
		return _('QWRT / OpenWrt (ubus)');
	if (node.proto === 'zmesh-ext' || node.proto === 'zmesh_ext')
		return 'ZMesh-Ext';
	if (node.proto === 'zml2')
		return 'ZMesh L2';
	if (node.proto === 'tplink-easymesh' || node.proto === 'tplink_tpds')
		return _('TP-Link Mesh+');
	if (node.proto === 'ext-ap')
		return _('Third-party Wired AP');
	if (node.proto === 'zte-1905' || node.proto === 'zte_oem')
		return _('ZTE Mesh');
	if (node.proto === 'easymesh')
		return 'EasyMesh';
	if (node.driver === 'ac-wired')
		return _('Wired AC');
	return 'ZMesh · ' + String(node.driver || 'nl80211').toUpperCase();
}

function backhaulLabel(bh) {
	if (bh === 'fttr')
		return _('FTTR Optical Backhaul');
	if (bh === 'wired')
		return _('Wired Backhaul');
	if (bh === 'mwds')
		return _('MWDS Wireless');
	if (bh === 'wds')
		return _('WDS Wireless');
	if (bh === 'l2tun')
		return 'L2TUN';
	return _('802.11s Wireless Backhaul');
}

function backhaulStyle(node, online) {
	var bh = node.backhaul_type;
	if (node.blocked) {
		return {
			color: 'var(--zmesh-err)',
			dash: '4,4',
			label: _('Node Isolated')
		};
	}
	if (online === false) {
		return {
			color: 'var(--zmesh-muted)',
			dash: '4,4',
			label: _('Node Offline')
		};
	}
	if (node.need_re_pair) {
		return {
			color: 'var(--zmesh-warn)',
			dash: '5,3',
			label: (node.tx_status === 'auth_failed') ? _('Pending Admin Auth') : _('Pending Passphrase Resync')
		};
	}
	if (node.proto === 'owrt-ubus' &&
	    (node.tx_status === 'conn_refused' || node.tx_status === 'conn_failed' || node.tx_status === 'rpc_timeout')) {
		return {
			color: 'var(--zmesh-warn)',
			dash: '5,3',
			label: _('ubus Unreachable')
		};
	}
	if (node.proto === 'owrt-ubus' && !node.encrypted_ready) {
		return {
			color: 'var(--zmesh-warn)',
			dash: '5,3',
			label: _('Pending Admin Auth')
		};
	}
	if (bh === 'fttr') {
		var isWeak = (node.optical_health === 'weak');
		var rxStr = (node.onu_rx_dbm !== undefined && node.onu_rx_dbm !== null) ?
			(' · ' + Number(node.onu_rx_dbm).toFixed(1) + 'dBm') : '';
		return {
			color: isWeak ? 'var(--zmesh-warn)' : '#0284c7',
			dash: null,
			label: 'FTTR · 2.5G' + rxStr
		};
	}
	if (bh === 'wired') {
		return {
			color: 'var(--zmesh-ok)',
			dash: null,
			label: _('Wired Backhaul')
		};
	}
	return {
		color: 'var(--zmesh-purple)',
		dash: '6,4',
		label: backhaulLabel(bh)
	};
}

function formatSpeedShort(mbps) {
	var v = Number(mbps || 0);
	if (!isFinite(v) || v <= 0)
		return '';
	if (v >= 9500) return '10G';
	if (v >= 4500) return '5G';
	if (v >= 2300) return '2.5G';
	if (v >= 950 && v <= 1050) return '1G';
	return Math.round(v) + 'M';
}

function formatWifiSpeedShort(mbps) {
	var v = Number(mbps || 0);
	if (!isFinite(v) || v <= 0)
		return '';
	return Math.round(v) + 'M';
}

function truncStr(str, maxChars) {
	var s = String(str || '');
	if (s.length <= maxChars)
		return s;
	return s.slice(0, Math.max(1, maxChars - 1)) + '…';
}

function approxTextPx(str, fontSize) {
	var s = String(str || '');
	var w = 0;
	for (var i = 0; i < s.length; i++)
		w += (s.charCodeAt(i) > 127) ? fontSize * 0.96 : fontSize * 0.58;
	return Math.ceil(w);
}

function truncPx(str, maxPx, fontSize) {
	var s = String(str || '');
	if (approxTextPx(s, fontSize) <= maxPx)
		return s;
	var ellPx = fontSize * 0.85;
	var w = 0;
	var out = '';
	for (var i = 0; i < s.length; i++) {
		var cw = (s.charCodeAt(i) > 127) ? fontSize * 0.96 : fontSize * 0.58;
		if (w + cw + ellPx > maxPx)
			break;
		w += cw;
		out += s.charAt(i);
	}
	return (out || s.slice(0, 1)) + '…';
}

var TOPO_STYLE_KEY = 'zmesh.topo.style.v1';
var TOPO_POS_KEY_PREFIX = 'zmesh.topo.pos.v1.';
var TOPO_STORE_KEYS = [
	'zmesh.topo.layout.v1',
	'zmesh.topo.style.v1',
	'zmesh.topo.pos.v1.modern',
	'zmesh.topo.pos.v1.classic',
	'zmesh.fp.plan.v1',
	'zmesh.fp.pos.v2',
	'zmesh.fp.edit.v1',
	'zmesh.fp.custom.v1',
	'zmesh.fp.expanded.v1',
	'zmesh.fp.groups.v1'
];
var activeTopoDrag = null;
var topoStorePromise = null;

function clearLegacyLocalStorage() {
	try {
		if (typeof window !== 'undefined' && window.localStorage) {
			TOPO_STORE_KEYS.forEach(function(k) {
				try { window.localStorage.removeItem(k); } catch (e) {}
			});
		}
	} catch (e) {}
}

function readLegacyLocalStorage() {
	var out = {};
	try {
		if (typeof window !== 'undefined' && window.localStorage) {
			TOPO_STORE_KEYS.forEach(function(k) {
				try {
					var v = window.localStorage.getItem(k);
					if (typeof v === 'string' && v.length > 0 && v.length <= 600000)
						out[k] = v;
				} catch (e) {}
			});
		}
	} catch (e) {}
	return out;
}

function ensureTopoStore(forceRefresh) {
	if (topoStorePromise && !forceRefresh)
		return topoStorePromise;
	topoStorePromise = callGetTopologyStore().then(function(res) {
		var data = (res && res.ok !== false && res.data && typeof res.data === 'object') ? res.data : {};
		var keys = Object.keys(data);
		var pending = (typeof fpMod.hasPendingPersist === 'function') && fpMod.hasPendingPersist();
		if (!keys.length && !pending) {
			var legacy = readLegacyLocalStorage();
			var lKeys = Object.keys(legacy);
			if (lKeys.length) {
				if (typeof fpMod.hydrateStore === 'function')
					fpMod.hydrateStore(legacy);
				return callSaveTopologyStore({ replace: legacy }).then(function(sr) {
					if (!sr || sr.ok !== false)
						clearLegacyLocalStorage();
					return legacy;
				}, function() {
					return legacy;
				});
			}
		}
		if (!pending && typeof fpMod.hydrateStore === 'function')
			fpMod.hydrateStore(data);
		if (keys.length)
			clearLegacyLocalStorage();
		return data;
	}).catch(function() {
		return {};
	});
	return topoStorePromise;
}

function topoStorageGet(key) {
	return (typeof fpMod.storeGet === 'function') ? fpMod.storeGet(key) : null;
}

function topoStorageSet(key, val) {
	if (typeof val !== 'string' || /(?:password|passwd|secret|token|private[_-]?key)/i.test(key))
		return;
	if (typeof fpMod.storeSet === 'function')
		fpMod.storeSet(key, val);
}

function getTopoStyle() {
	return topoStorageGet(TOPO_STYLE_KEY) === 'classic' ? 'classic' : 'modern';
}

function setTopoStyle(style) {
	topoStorageSet(TOPO_STYLE_KEY, style === 'modern' ? 'modern' : 'classic');
}

function topoPosKey(style) {
	return TOPO_POS_KEY_PREFIX + (style === 'modern' ? 'modern' : 'classic');
}

function loadTopoPositions(style) {
	var raw = topoStorageGet(topoPosKey(style));
	if (!raw)
		return {};
	try {
		var parsed = JSON.parse(raw);
		return (parsed && typeof parsed === 'object' && !Array.isArray(parsed)) ? parsed : {};
	} catch (e) {
		return {};
	}
}

function saveTopoPositions(style, positions) {
	try {
		topoStorageSet(topoPosKey(style), JSON.stringify(positions || {}));
	} catch (e) {}
}

function hasTopoPositions(style) {
	return Object.keys(loadTopoPositions(style || getTopoStyle())).length > 0;
}

function clearTopoPositions(style) {
	if (typeof fpMod.storeRemove === 'function')
		fpMod.storeRemove(topoPosKey(style || getTopoStyle()));
}

function isTopoDragging() {
	return !!activeTopoDrag;
}

function clampNum(v, lo, hi) {
	if (hi < lo)
		return lo;
	return Math.min(hi, Math.max(lo, v));
}

function scheduleFrame(cb) {
	if (typeof window !== 'undefined' && typeof window.requestAnimationFrame === 'function')
		return window.requestAnimationFrame(cb);
	return window.setTimeout(cb, 16);
}
function cancelFrame(id) {
	if (id == null || typeof window === 'undefined')
		return;
	if (typeof window.cancelAnimationFrame === 'function')
		window.cancelAnimationFrame(id);
	else if (typeof window.clearTimeout === 'function')
		window.clearTimeout(id);
}

/* Free-form floor plan topology: devices are placed at normalised positions
 * on the selected plan (or auto-arranged into rooms), clients follow their
 * parent AP unless individually pinned, and all links are recomputed live
 * while dragging. */
function floorplanFreePath(x1, y1, x2, y2, bend) {
	var dx = x2 - x1, dy = y2 - y1;
	var len = Math.sqrt(dx * dx + dy * dy) || 1;
	var nx = -dy / len, ny = dx / len;
	var c1x = x1 + dx * 0.33 + nx * bend;
	var c1y = y1 + dy * 0.33 + ny * bend;
	var c2x = x1 + dx * 0.66 + nx * bend;
	var c2y = y1 + dy * 0.66 + ny * bend;
	var mx = (x1 + 3 * c1x + 3 * c2x + x2) / 8;
	var my = (y1 + 3 * c1y + 3 * c2y + y2) / 8;
	function r(v) { return Math.round(v * 10) / 10; }
	return {
		d: 'M ' + r(x1) + ' ' + r(y1) + ' C ' + r(c1x) + ' ' + r(c1y) + ', ' + r(c2x) + ' ' + r(c2y) + ', ' + r(x2) + ' ' + r(y2),
		mx: mx,
		my: my
	};
}


var FP_EXPANDED_KEY = 'zmesh.fp.expanded.v1';
var FP_GROUPS_KEY = 'zmesh.fp.groups.v1';

var FALLBACK_GROUP_SVG = 'data:image/svg+xml;charset=utf-8,' + encodeURIComponent(
	'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 24 24" fill="none" stroke="#60a5fa" stroke-width="1.7" stroke-linecap="round" stroke-linejoin="round">' +
	'<rect x="2.5" y="6.5" width="12" height="10" rx="2"/>' +
	'<rect x="9.5" y="2.5" width="12" height="10" rx="2" fill="rgba(96,165,250,0.16)"/>' +
	'<path d="M6 19.5h12M9 16.5v3M15 12.5v7"/></svg>'
);

function fpText(en, zh) {
	var t = _(en);
	if (t !== en)
		return t;
	var lang = (typeof document !== 'undefined' && document.documentElement && document.documentElement.lang) ?
		String(document.documentElement.lang).toLowerCase() : '';
	if (!lang && typeof L !== 'undefined' && L && L.env && L.env.lang)
		lang = String(L.env.lang).toLowerCase();
	return (lang.indexOf('zh') === 0 || _('Online') !== 'Online') ? zh : t;
}

function fpRouterKey(nodeOrKey) {
	if (typeof nodeOrKey === 'string')
		return nodeOrKey;
	if (!nodeOrKey || typeof nodeOrKey !== 'object')
		return '';
	if (nodeOrKey.__topoNodeKey)
		return nodeOrKey.__topoNodeKey;
	return 'n:' + String(nodeOrKey.node_id || nodeOrKey.al_mac || nodeOrKey.br_mac || nodeOrKey.hostname || '');
}

function loadFpExpandedMap() {
	var raw = topoStorageGet(FP_EXPANDED_KEY);
	if (!raw)
		return {};
	try {
		var parsed = JSON.parse(raw);
		return (parsed && typeof parsed === 'object' && !Array.isArray(parsed)) ? parsed : {};
	} catch (e) {
		return {};
	}
}

function getFpExpanded(planId) {
	var all = loadFpExpandedMap();
	var pid = String(planId || 'default');
	var m = all[pid];
	return (m && typeof m === 'object' && !Array.isArray(m)) ? m : {};
}

function setFpExpanded(planId, routerKey, expanded) {
	var all = loadFpExpandedMap();
	var pid = String(planId || 'default');
	var cur = (all[pid] && typeof all[pid] === 'object' && !Array.isArray(all[pid])) ? all[pid] : {};
	if (expanded)
		cur[routerKey] = true;
	else
		delete cur[routerKey];
	if (Object.keys(cur).length)
		all[pid] = cur;
	else
		delete all[pid];
	try {
		topoStorageSet(FP_EXPANDED_KEY, JSON.stringify(all));
	} catch (e) {}
}

function isFpClientsExpanded(planId, nodeOrKey) {
	var k = fpRouterKey(nodeOrKey);
	if (!k)
		return false;
	return !!getFpExpanded(planId)[k];
}

function setFpClientsExpanded(planId, nodeOrKey, expanded) {
	var k = fpRouterKey(nodeOrKey);
	if (!k)
		return;
	setFpExpanded(planId, k, !!expanded);
}

var FP_BAND_RGB = {
	'2g': [ 56, 189, 248 ],
	'5g': [ 192, 132, 252 ],
	'wired': [ 52, 211, 153 ],
	'other': [ 148, 163, 184 ]
};

function fpClassifyClientBand(cli) {
	if (!cli || typeof cli !== 'object')
		return 'other';
	var ct = String(cli.conn_type || '').toLowerCase();
	if (ct === 'wired' || ct === 'lan')
		return 'wired';
	var b = String(cli.band || cli.subband || '').toLowerCase();
	if (b.indexOf('5g') !== -1 || b === '5')
		return '5g';
	if (b.indexOf('2.4') !== -1 || b.indexOf('2g') !== -1 || b === '2')
		return '2g';
	var fq = Number(cli.freq || 0);
	if (fq >= 4900)
		return '5g';
	if (fq >= 2400 && fq < 2500)
		return '2g';
	return 'other';
}

function fpRgbStr(rgb) {
	return 'rgb(' + rgb[0] + ', ' + rgb[1] + ', ' + rgb[2] + ')';
}

function fpClientDotColor(cli) {
	return fpRgbStr(FP_BAND_RGB[fpClassifyClientBand(cli)] || FP_BAND_RGB.other);
}

function fpClientDotLabel(cli) {
	var k = fpClassifyClientBand(cli);
	if (k === '2g')
		return '2.4G';
	if (k === '5g')
		return '5G';
	if (k === 'wired')
		return fpText('Wired', '有线');
	return fpText('Wi-Fi', '无线');
}

function fpGroupDotInfo(onlineEntries, offlineCount) {
	var cnt = { '2g': 0, '5g': 0, 'wired': 0, 'other': 0 };
	var sr = 0, sg = 0, sb = 0, total = 0;
	(Array.isArray(onlineEntries) ? onlineEntries : []).forEach(function(oe) {
		var k = fpClassifyClientBand(oe && oe.client);
		cnt[k] = (cnt[k] || 0) + 1;
		var rgb = FP_BAND_RGB[k] || FP_BAND_RGB.other;
		sr += rgb[0];
		sg += rgb[1];
		sb += rgb[2];
		total++;
	});
	var color = total > 0 ?
		fpRgbStr([ Math.round(sr / total), Math.round(sg / total), Math.round(sb / total) ]) :
		fpRgbStr(FP_BAND_RGB.other);
	var parts = [
		fpText('2.4G: %d', '2.4G: %d 台').format(cnt['2g']),
		fpText('5G: %d', '5G: %d 台').format(cnt['5g']),
		fpText('Wired: %d', '有线: %d 台').format(cnt.wired)
	];
	if (cnt.other > 0)
		parts.push(fpText('Other: %d', '其他: %d 台').format(cnt.other));
	if (offlineCount > 0)
		parts.push(fpText('Offline: %d', '离线: %d 台').format(offlineCount));
	return { color: color, counts: cnt, tip: parts.join(' · ') };
}

function fpClientId(c) {
	if (!c || typeof c !== 'object')
		return '';
	if (c.mac)
		return String(c.mac).trim().toLowerCase();
	return String(c.ip || c.hostname || '').trim().toLowerCase();
}

function loadFpGroupsAll() {
	var raw = topoStorageGet(FP_GROUPS_KEY);
	if (!raw)
		return {};
	try {
		var parsed = JSON.parse(raw);
		return (parsed && typeof parsed === 'object' && !Array.isArray(parsed)) ? parsed : {};
	} catch (e) {
		return {};
	}
}

function sanitizeFpGroups(list) {
	if (!Array.isArray(list))
		return [];
	var out = [];
	var seenId = Object.create(null);
	var seenMem = Object.create(null);
	list.forEach(function(g) {
		if (!g || typeof g !== 'object')
			return;
		var id = cleanUiText(g.id, 48);
		if (!/^[A-Za-z0-9_.:-]+$/.test(id) || seenId[id])
			return;
		var mems = [];
		(Array.isArray(g.members) ? g.members : []).forEach(function(m) {
			var cid = cleanUiText(m, 64).toLowerCase();
			if (cid && !seenMem[cid] && mems.indexOf(cid) === -1)
				mems.push(cid);
		});
		if (mems.length < 2)
			return;
		seenId[id] = true;
		mems.forEach(function(c) { seenMem[c] = true; });
		out.push({ id: id, name: cleanUiText(g.name, 40), members: mems });
	});
	return out;
}

function getFpGroups(planId) {
	var all = loadFpGroupsAll();
	return sanitizeFpGroups(all[String(planId || 'default')]);
}

function saveFpGroups(planId, list) {
	var all = loadFpGroupsAll();
	var pid = String(planId || 'default');
	var clean = sanitizeFpGroups(list);
	if (clean.length)
		all[pid] = clean;
	else
		delete all[pid];
	try {
		topoStorageSet(FP_GROUPS_KEY, JSON.stringify(all));
	} catch (e) {}
	return clean;
}

function fpNextDefaultGroupName(planId) {
	var used = {};
	getFpGroups(planId).forEach(function(g) {
		if (g && g.name)
			used[String(g.name).trim()] = true;
	});
	var prefix = fpText('Device Group ', '设备集合');
	for (var idx = 1; idx < 10000; idx++) {
		var cand = prefix + idx;
		if (!used[cand])
			return cand;
	}
	return prefix + Date.now();
}

function fpNormPos(cx, cy, W, H) {
	return {
		x: Math.round((cx / W) * 10000) / 10000,
		y: Math.round((cy / H) * 10000) / 10000
	};
}

function fpReadSnap(container) {
	if (!container || typeof container.querySelector !== 'function')
		return null;
	var s = container.querySelector('svg.zmesh-fp-svg');
	return (s && s.__fpLayoutSnapshot) ? s.__fpLayoutSnapshot : null;
}

function fpSnapshotOtherPositions(planId, snap, opts) {
	if (!snap || !snap.W || !snap.H || !Array.isArray(snap.items))
		return;
	opts = opts || {};
	var pid = String(planId || snap.planId || 'default');
	var pos = floorplan.getDevicePositions(pid) || {};
	var skipKeys = opts.skipKeys || {};
	var skipCids = opts.skipCids || {};
	var changed = false;

	snap.items.forEach(function(it) {
		if (!it || it.kind === 'router' || it.kind === 'client_more' || !it.key)
			return;
		if (it.kind !== 'client' && it.kind !== 'client_group')
			return;
		if (skipKeys[it.key])
			return;
		if (it.kind === 'client' && it.client && skipCids[fpClientId(it.client)])
			return;
		if (!isFinite(it.cx) || !isFinite(it.cy))
			return;
		if (!pos[it.key]) {
			pos[it.key] = fpNormPos(it.cx, it.cy, snap.W, snap.H);
			if (it.kind === 'client')
				pos[it.key].auto = true;
			changed = true;
		}
	});

	if (opts.pinKey && opts.pinItem && isFinite(opts.pinItem.cx) && isFinite(opts.pinItem.cy)) {
		pos[opts.pinKey] = fpNormPos(opts.pinItem.cx, opts.pinItem.cy, snap.W, snap.H);
		changed = true;
	}
	if (Array.isArray(opts.deleteKeys)) {
		opts.deleteKeys.forEach(function(k) {
			if (k && pos[k]) {
				delete pos[k];
				changed = true;
			}
		});
	}
	if (changed)
		floorplan.saveDevicePositions(pos, pid);
}

function upsertFpGroup(planId, group, container) {
	var pid = String(planId || 'default');
	var cur = getFpGroups(pid);
	var rawM = Array.isArray(group && group.members) ? group.members : [];
	var mems = [];
	rawM.forEach(function(m) {
		var cid = cleanUiText(m, 64).toLowerCase();
		if (cid && mems.indexOf(cid) === -1)
			mems.push(cid);
	});
	if (mems.length < 2)
		return null;
	var rawId = cleanUiText(group && group.id, 48);
	var id = /^[A-Za-z0-9_.:-]+$/.test(rawId) ? rawId :
		('g_' + Date.now().toString(36) + '_' + Math.random().toString(36).slice(2, 6));
	var name = cleanUiText(group && group.name, 40) || fpNextDefaultGroupName(pid);
	var memSet = {};
	mems.forEach(function(c) { memSet[c] = true; });
	var next = [];
	var updated = false;
	var removedIds = {};
	var deleteKeys = [];
	cur.forEach(function(g) {
		if (g.id === id) {
			next.push({ id: id, name: name, members: mems });
			updated = true;
		} else {
			var rem = g.members.filter(function(c) { return !memSet[c]; });
			if (rem.length >= 2) {
				next.push({ id: g.id, name: g.name, members: rem });
			} else {
				removedIds[g.id] = true;
				deleteKeys.push('g:' + g.id);
			}
		}
	});
	if (!updated)
		next.push({ id: id, name: name, members: mems });

	var snap = fpReadSnap(container);
	if (snap) {
		try {
			var posNow = floorplan.getDevicePositions(pid) || {};
			var skipKeys = {};
			skipKeys['g:' + id] = true;
			deleteKeys.forEach(function(k) { skipKeys[k] = true; });
			var pinKey = null, pinItem = null;
			if (updated) {
				if (!posNow['g:' + id]) {
					for (var ui = 0; ui < snap.items.length; ui++) {
						var uit = snap.items[ui];
						if (uit && uit.key === 'g:' + id) {
							pinKey = 'g:' + id;
							pinItem = uit;
							break;
						}
					}
				}
			} else {
				var bestFixed = null, bestAny = null, remFixed = null, remAny = null;
				snap.items.forEach(function(it) {
					if (!it)
						return;
					if (it.kind === 'client' && it.client && memSet[fpClientId(it.client)]) {
						if (it.fixed && !bestFixed)
							bestFixed = it;
						if (!bestAny)
							bestAny = it;
					} else if (it.kind === 'client_group' && it.group && removedIds[it.group.id]) {
						if (it.fixed && !remFixed)
							remFixed = it;
						if (!remAny)
							remAny = it;
					}
				});
				pinItem = bestFixed || bestAny || remFixed || remAny;
				if (pinItem)
					pinKey = 'g:' + id;
			}
			fpSnapshotOtherPositions(pid, snap, {
				skipKeys: skipKeys,
				skipCids: memSet,
				pinKey: pinKey,
				pinItem: pinItem,
				deleteKeys: deleteKeys
			});
		} catch (e) {}
	} else if (deleteKeys.length) {
		try {
			var dp = floorplan.getDevicePositions(pid) || {};
			var dc = false;
			deleteKeys.forEach(function(k) {
				if (dp[k]) {
					delete dp[k];
					dc = true;
				}
			});
			if (dc)
				floorplan.saveDevicePositions(dp, pid);
		} catch (e) {}
	}
	saveFpGroups(pid, next);
	return { id: id, name: name, members: mems };
}

function deleteFpGroup(planId, groupId, container) {
	var pid = String(planId || 'default');
	var gid = String(groupId || '');
	var next = getFpGroups(pid).filter(function(g) { return g.id !== gid; });
	var snap = fpReadSnap(container);
	if (snap) {
		try {
			var sk = {};
			sk['g:' + gid] = true;
			fpSnapshotOtherPositions(pid, snap, { skipKeys: sk, deleteKeys: [ 'g:' + gid ] });
		} catch (e) {}
	} else {
		try {
			var pos = floorplan.getDevicePositions(pid);
			if (pos && pos['g:' + gid]) {
				delete pos['g:' + gid];
				floorplan.saveDevicePositions(pos, pid);
			}
		} catch (e) {}
	}
	saveFpGroups(pid, next);
}

function mergeFpItems(planId, srcItem, tgtItem, W, H, allItems) {
	var pid = String(planId || 'default');
	var mems = [];
	function addId(x) {
		var cid = String(x || '').trim().toLowerCase();
		if (cid && mems.indexOf(cid) === -1)
			mems.push(cid);
	}
	function collect(it) {
		if (it.kind === 'client_group' && it.group && Array.isArray(it.group.members))
			it.group.members.forEach(addId);
		else if (it.kind === 'client' && it.client)
			addId(fpClientId(it.client));
	}
	collect(tgtItem);
	collect(srcItem);
	if (mems.length < 2)
		return null;
	var id = '';
	var name = '';
	if (tgtItem.kind === 'client_group' && tgtItem.group) {
		id = tgtItem.group.id;
		name = tgtItem.group.name;
	} else if (srcItem.kind === 'client_group' && srcItem.group) {
		id = srcItem.group.id;
		name = srcItem.group.name;
	} else {
		name = fpNextDefaultGroupName(pid);
	}
	var beforeIds = {};
	getFpGroups(pid).forEach(function(g) { beforeIds[g.id] = true; });
	var saved = upsertFpGroup(pid, { id: id, name: name, members: mems });
	if (saved && W && H) {
		try {
			var afterIds = {};
			getFpGroups(pid).forEach(function(g) { afterIds[g.id] = true; });
			var delKeys = [];
			Object.keys(beforeIds).forEach(function(bid) {
				if (!afterIds[bid])
					delKeys.push('g:' + bid);
			});
			var skipKeys = {};
			if (srcItem && srcItem.key)
				skipKeys[srcItem.key] = true;
			if (tgtItem && tgtItem.key)
				skipKeys[tgtItem.key] = true;
			skipKeys['g:' + saved.id] = true;
			delKeys.forEach(function(k) { skipKeys[k] = true; });
			var skipCids = {};
			mems.forEach(function(c) { skipCids[c] = true; });
			if (Array.isArray(allItems)) {
				fpSnapshotOtherPositions(pid, { planId: pid, W: W, H: H, items: allItems }, {
					skipKeys: skipKeys,
					skipCids: skipCids,
					pinKey: 'g:' + saved.id,
					pinItem: tgtItem,
					deleteKeys: delKeys
				});
			} else {
				var pos = floorplan.getDevicePositions(pid) || {};
				if (tgtItem && isFinite(tgtItem.cx) && isFinite(tgtItem.cy))
					pos['g:' + saved.id] = fpNormPos(tgtItem.cx, tgtItem.cy, W, H);
				delKeys.forEach(function(k) { delete pos[k]; });
				floorplan.saveDevicePositions(pos, pid);
			}
		} catch (e) {}
	}
	return saved;
}

function getFpNodeOverflowInfo(planId, nodes, node) {
	var list = Array.isArray(nodes) ? nodes : [];
	var groups = getFpGroups(planId);
	var memberGroup = {};
	groups.forEach(function(g) {
		g.members.forEach(function(m) { memberGroup[m] = g; });
	});
	var onlineByGroup = {};
	var totalCountByNode = {};
	var root = list.find(function(n) { return n.role === 'controller' || n.role === 'master'; }) || list[0];
	list.forEach(function(n, idx) {
		var k = n.__topoNodeKey || ('n:' + String(n.node_id || n.al_mac || n.br_mac || n.hostname || ('idx' + idx)));
		var isRoot = (n === root);
		var clis = Array.isArray(n.clients) ? n.clients : [];
		if (!clis.length || (n.online === false && !isRoot)) {
			totalCountByNode[k] = 0;
			return;
		}
		var ungrouped = 0;
		clis.forEach(function(c) {
			var cid = fpClientId(c);
			var grp = cid ? memberGroup[cid] : null;
			if (grp) {
				if (!onlineByGroup[grp.id])
					onlineByGroup[grp.id] = {};
				onlineByGroup[grp.id][k] = (onlineByGroup[grp.id][k] || 0) + 1;
			} else {
				ungrouped++;
			}
		});
		totalCountByNode[k] = ungrouped;
	});
	groups.forEach(function(g) {
		var counts = onlineByGroup[g.id];
		if (!counts)
			return;
		var bestK = null, bestC = -1;
		Object.keys(counts).forEach(function(k) {
			var isR = (root && k === (root.__topoNodeKey || ('n:' + String(root.node_id || root.al_mac || root.br_mac || root.hostname || ''))));
			var score = counts[k] * 2 + (isR ? 1 : 0);
			if (score > bestC) {
				bestC = score;
				bestK = k;
			}
		});
		if (bestK !== null)
			totalCountByNode[bestK] = (totalCountByNode[bestK] || 0) + 1;
	});
	var rk = fpRouterKey(node);
	var unitCount = totalCountByNode[rk] || 0;
	return { unitCount: unitCount, hasOverflow: unitCount > 6, expanded: isFpClientsExpanded(planId, rk) };
}

/* Window listeners also see contacts outside the captured node. */
function sameDragPointer(start, e) {
	return start.pointerId == null || e.pointerId === start.pointerId;
}

/* Low-pitch 3D label avoidance: at very shallow camera pitches room labels
 * visibly pile up, so hide the secondary area row of lower-priority labels
 * that collide with a kept label, and hide the whole label group if it still
 * overlaps.  Strictly a no-op in 2D and for normal 3D pitches (>= 15 deg). */
function applyLowPitchLabelAvoidance(svg, isoMode, isoM, plan) {
	if (!isoMode || !isoM || !isoM.cam || !(Number(isoM.cam.pitch) < 15))
		return false;
	if (!svg || !svg.classList)
		return false;
	svg.classList.add('is-low-pitch');
	var layer = (typeof svg.querySelector === 'function') ? svg.querySelector('.zmesh-fp-label-layer') : null;
	if (!layer || typeof layer.querySelectorAll !== 'function')
		return true;
	var groups = Array.prototype.slice.call(layer.querySelectorAll('.zmesh-fp-label-group'));
	if (!groups.length)
		return true;
	var areaById = {};
	(plan && Array.isArray(plan.rooms) ? plan.rooms : []).forEach(function(rm) {
		if (rm && rm.id != null)
			areaById[String(rm.id)] = (Number(rm.w) || 0) * (Number(rm.h) || 0);
	});
	function parseTranslate(g) {
		var tr = (g.getAttribute && g.getAttribute('transform')) || '';
		var mt = /translate\(\s*([-+0-9.eE]+)[ ,]+([-+0-9.eE]+)\s*\)/.exec(tr);
		return mt ? { x: Number(mt[1]) || 0, y: Number(mt[2]) || 0 } : { x: 0, y: 0 };
	}
	function boxOf(g) {
		var off = parseTranslate(g);
		var chip = (typeof g.querySelector === 'function') ? g.querySelector('.zmesh-fp-label-chip') : null;
		var x, y, w, h;
		if (chip) {
			x = Number(chip.getAttribute('x')); y = Number(chip.getAttribute('y'));
			w = Number(chip.getAttribute('width')); h = Number(chip.getAttribute('height'));
		}
		if (!isFinite(x) || !isFinite(y) || !isFinite(w) || !isFinite(h) || w <= 0 || h <= 0) {
			var ax = Number(g.getAttribute('data-anchor-x')), ay = Number(g.getAttribute('data-anchor-y'));
			if (!isFinite(ax) || !isFinite(ay))
				return null;
			var nameEl = (typeof g.querySelector === 'function') ? g.querySelector('.zmesh-fp-label') : null;
			var fs = (nameEl && Number(nameEl.getAttribute('font-size'))) || 13;
			var txt = (nameEl && nameEl.textContent) || '';
			w = Math.min(220, Math.max(40, txt.length * fs * 0.78 + 28));
			h = fs * 1.45 + 12;
			x = ax - w / 2; y = ay - h / 2;
		}
		/* A small safety margin compensates for font metrics differences
		 * between the estimate above and the rendered glyphs. */
		return { x: x + off.x - 4, y: y + off.y - 4, w: w + 8, h: h + 8 };
	}
	function overlaps(a, b) {
		return a.x < b.x + b.w && a.x + a.w > b.x && a.y < b.y + b.h && a.y + a.h > b.y;
	}
	var items = [];
	groups.forEach(function(g, idx) {
		var rid = String((g.getAttribute && g.getAttribute('data-room-id')) || '');
		var box = boxOf(g);
		if (!box)
			return;
		items.push({ g: g, idx: idx, area: (rid in areaById) ? areaById[rid] : -1, box: box });
	});
	/* Larger rooms keep their label; equal areas fall back to DOM order. */
	items.sort(function(a, b) { return (b.area - a.area) || (a.idx - b.idx); });
	var placed = [];
	items.forEach(function(it) {
		var g = it.g, box = it.box;
		var hit = false;
		for (var i = 0; i < placed.length; i++) {
			if (overlaps(box, placed[i])) { hit = true; break; }
		}
		if (hit) {
			var areaEl = (typeof g.querySelector === 'function') ? g.querySelector('.zmesh-fp-area') : null;
			var delta = 0;
			if (areaEl) {
				var afs = Number(areaEl.getAttribute('font-size')) || 10;
				delta = afs + 5;
				try {
					if (areaEl.style)
						areaEl.style.display = 'none';
					areaEl.setAttribute('style', 'display:none');
				} catch (e) {}
			}
			if (delta > 0) {
				box = { x: box.x, y: box.y, w: box.w, h: Math.max(12, box.h - delta) };
				hit = false;
				for (var j = 0; j < placed.length; j++) {
					if (overlaps(box, placed[j])) { hit = true; break; }
				}
			}
		}
		if (hit) {
			if (g.classList)
				g.classList.add('is-label-avoided');
			return;
		}
		placed.push(box);
	});
	return true;
}

function renderFloorplanTopologySvg(nodes, onSelectNode, opts) {
	opts = opts || {};
	var list = Array.isArray(nodes) ? nodes : [];
	var style = (opts.style === 'modern' || opts.style === 'classic') ? opts.style : getTopoStyle();
	var modern = (style !== 'classic');
	var shadowsEnabled = false;
	var plan = opts.plan || floorplan.getActivePlan();
	var W = plan.width || 1000, H = plan.height || 680;
	var positions = floorplan.getDevicePositions(plan.id);
	var expandedMap = getFpExpanded(plan.id);
	var MAX_VISIBLE_CLI = 6;
	var RW = modern ? 178 : 168, RH = modern ? 68 : 62;
	var CW = modern ? 116 : 110, CH = modern ? 38 : 36;
	var MH = modern ? 32 : 28;
	var MARGIN = 4;

	var svg = svgEl('svg', {
		'class': 'zmesh-topo-svg zmesh-fp-svg' + (modern ? ' zmesh-topo-modern' : ''),
		'data-style': style,
		'data-layout': 'floorplan',
		'data-plan': plan.id,
		'width': '100%',
		'viewBox': '0 0 ' + W + ' ' + H,
		'preserveAspectRatio': 'xMidYMid meet',
		'data-natural-w': String(W),
		'data-natural-h': String(H),
		'style': '--zmesh-topo-w:100%;aspect-ratio:' + W + '/' + H + ';'
	});


	var isoMode = !!(floorplan.getView3D && floorplan.getView3D() && plan.kind !== 'custom');
	var isoM = isoMode ? floorplan.isoMatrix(plan) : null;
	svg._zmeshIsoMatrix = isoM;
	var edgeHost = svg;
	svg.appendChild(floorplan.buildBackgroundGroup(plan, { iso: isoMode }));
	if (isoMode) {
		edgeHost = svgEl('g', { 'class': 'zmesh-fp-iso-edges', 'transform': floorplan.isoMatrixStr(isoM) });
		svg.appendChild(edgeHost);
	}
	svg.appendChild(floorplan.buildRoomOverlayGroup(plan, { iso: isoMode }));

	if (!list.length)
		return svg;

	var root = list.find(function(n) { return n.role === 'controller' || n.role === 'master'; }) || list[0];
	var byIdItem = {};
	list.forEach(function(n, idx) {
		if (!n.__topoNodeKey)
			n.__topoNodeKey = 'n:' + String(n.node_id || n.al_mac || n.br_mac || n.hostname || ('idx' + idx));
	});
	var routerItems = list.map(function(n) {
		return {
			kind: 'router', node: n, key: n.__topoNodeKey,
			w: RW, h: RH, childrenClients: [], parent: null, fixed: false
		};
	});
	routerItems.forEach(function(item) { byIdItem[item.node.node_id] = item; });
	var rootItem = byIdItem[root.node_id] || routerItems[0];

	routerItems.forEach(function(item) {
		if (item === rootItem)
			return;
		var pid = item.node.parent_node_id;
		item.parent = (pid && byIdItem[pid] && byIdItem[pid] !== item) ? byIdItem[pid] : rootItem;
	});
	function reachesRoot(item) {
		var seen = {}, cur = item;
		while (cur) {
			if (cur === rootItem)
				return true;
			if (seen[cur.key])
				return false;
			seen[cur.key] = true;
			cur = cur.parent;
		}
		return false;
	}
	routerItems.forEach(function(item) {
		if (item !== rootItem && !reachesRoot(item))
			item.parent = rootItem;
	});

	var edges = [];
	var allItems = [];
	routerItems.forEach(function(item) {
		allItems.push(item);
		if (item !== rootItem && item.parent)
			edges.push({ parent: item.parent, child: item });
	});
	var fpGroups = getFpGroups(plan.id);
	var memberGroupMap = {};
	fpGroups.forEach(function(g) {
		g.members.forEach(function(cid) { memberGroupMap[cid] = g; });
	});
	var cliIndex = {};
	var displayUnitsByRouter = {};
	routerItems.forEach(function(item) { displayUnitsByRouter[item.key] = []; });
	routerItems.forEach(function(item) {
		var n = item.node;
		var isRootNode = (item === rootItem);
		var clis = Array.isArray(n.clients) ? n.clients : [];
		if (!clis.length || (n.online === false && !isRootNode))
			return;
		clis.forEach(function(c, ci) {
			var cid = fpClientId(c);
			if (cid && !cliIndex[cid])
				cliIndex[cid] = { client: c, routerItem: item, node: n };
			if (!cid || !memberGroupMap[cid]) {
				displayUnitsByRouter[item.key].push({
					kind: 'client', client: c, parentNode: n, parentItem: item,
					key: 'c:' + item.key + ':' + String(c.mac || c.ip || c.hostname || ('idx' + ci)),
					w: CW, h: CH, fixed: false
				});
			}
		});
	});
	fpGroups.forEach(function(g) {
		var onlineEntries = [];
		var offlineIds = [];
		var rCounts = {};
		var pItems = [];
		var pSeen = {};
		g.members.forEach(function(cid) {
			var entry = cliIndex[cid];
			if (entry) {
				onlineEntries.push({ cid: cid, client: entry.client, routerItem: entry.routerItem, node: entry.node });
				var rk = entry.routerItem.key;
				rCounts[rk] = (rCounts[rk] || 0) + 1;
				if (!pSeen[rk]) {
					pSeen[rk] = true;
					pItems.push(entry.routerItem);
				}
			} else {
				offlineIds.push(cid);
			}
		});
		if (!onlineEntries.length)
			return;
		var primary = pItems[0];
		var bestScore = -1;
		pItems.forEach(function(ri) {
			var sc = rCounts[ri.key] * 2 + (ri === rootItem ? 1 : 0);
			if (sc > bestScore) {
				bestScore = sc;
				primary = ri;
			}
		});
		displayUnitsByRouter[primary.key].unshift({
			kind: 'client_group', group: g,
			onlineEntries: onlineEntries, offlineIds: offlineIds,
			totalCount: g.members.length, onlineCount: onlineEntries.length,
			parentNode: primary.node, parentItem: primary, parentItems: pItems,
			key: 'g:' + g.id, w: CW, h: CH, fixed: false
		});
	});
	routerItems.forEach(function(item) {
		var units = displayUnitsByRouter[item.key] || [];
		if (!units.length)
			return;
		var hasOverflow = units.length > MAX_VISIBLE_CLI;
		var isExpanded = hasOverflow && !!expandedMap[item.key];
		var showList = (hasOverflow && !isExpanded) ? units.slice(0, MAX_VISIBLE_CLI - 1) : units;
		showList.forEach(function(u) {
			item.childrenClients.push(u);
			allItems.push(u);
			if (u.kind === 'client_group' && Array.isArray(u.parentItems)) {
				u.parentItems.forEach(function(pi) { edges.push({ parent: pi, child: u }); });
			} else {
				edges.push({ parent: item, child: u });
			}
		});
		if (hasOverflow && !isExpanded) {
			var hiddenCount = units.length - (MAX_VISIBLE_CLI - 1);
			var toggleLabel = fpText('+%d clients · Expand', '+ %d 台终端 · 展开').format(hiddenCount);
			var toggleTitle = fpText('Click to expand all %d items for placement', '点击展开全部 %d 项以便摆放').format(units.length);
			var toggleW = Math.max(CW, Math.round(approxTextPx(toggleLabel, modern ? 10.4 : 10) + 22));
			var moreItem = {
				kind: 'client_more', moreCount: hiddenCount, totalCount: units.length,
				expanded: false, toggleLabel: toggleLabel, toggleTitle: toggleTitle,
				parentNode: item.node, parentItem: item,
				key: 'm:' + item.key, w: toggleW, h: MH, fixed: false
			};
			item.childrenClients.push(moreItem);
			allItems.push(moreItem);
			edges.push({ parent: item, child: moreItem });
		}
	});

	/* Shadow filters depend on the rendered card count (routers + visible client
	 * cards), not just the number of APs. */
	shadowsEnabled = modern && allItems.length <= SHADOW_NODE_LIMIT;
	if (shadowsEnabled) {
		var defs = svgEl('defs', {});
		var filter = svgEl('filter', {
			'id': 'zmeshFpShadow',
			'x': '-25%', 'y': '-25%', 'width': '150%', 'height': '170%',
			'color-interpolation-filters': 'sRGB'
		});
		filter.appendChild(svgEl('feDropShadow', {
			'dx': '0', 'dy': '5', 'stdDeviation': '7',
			'flood-color': '#0f172a', 'flood-opacity': '0.16'
		}));
		defs.appendChild(filter);
		svg.appendChild(defs);
	}

	function unprojectIso(m, sx, sy) {
		var det = m.a * m.d - m.b * m.c;
		if (!det)
			return { x: sx, y: sy };
		var rx = sx - m.e, ry = sy - m.f;
		return {
			x: (m.d * rx - m.c * ry) / det,
			y: (-m.b * rx + m.a * ry) / det
		};
	}

	function clampCenter(cx, cy, item) {
		var hw = item.w / 2 + MARGIN, hh = item.h / 2 + MARGIN;
		if (isoMode) {
			hw = Math.min(hw, Math.max(16, W * 0.03));
			hh = Math.min(hh, Math.max(16, H * 0.03));
		}
		return {
			x: Math.min(W - hw, Math.max(hw, cx)),
			y: Math.min(H - hh, Math.max(hh, cy))
		};
	}

	var orderedRouters = [ rootItem ].concat(routerItems.filter(function(it) { return it !== rootItem; }));
	var suggested = floorplan.suggestRouterCenters(plan, orderedRouters.length);
	orderedRouters.forEach(function(item, idx) {
		var saved = positions[item.key];
		var cx, cy;
		if (saved) {
			cx = saved.x * W;
			cy = saved.y * H;
			item.fixed = true;
		} else {
			var sc = suggested[idx] || suggested[0] || { x: 0.5, y: 0.45 };
			cx = sc.x * W;
			cy = sc.y * H;
		}
		var clamped = clampCenter(cx, cy, item);
		item.cx = clamped.x;
		item.cy = clamped.y;
		item.x = Math.round(item.cx - item.w / 2);
		item.y = Math.round(item.cy - item.h / 2);
	});

	function layoutAutoClients(routerItem) {
		var kids = routerItem.childrenClients || [];
		if (!kids.length)
			return;
		var unfixed = [];
		var fixedList = [];
		kids.forEach(function(it) {
			if (it.fixed) {
				var cl = clampCenter(it.cx, it.cy, it);
				it.cx = cl.x;
				it.cy = cl.y;
				it.x = Math.round(it.cx - it.w / 2);
				it.y = Math.round(it.cy - it.h / 2);
				fixedList.push(it);
			} else {
				unfixed.push(it);
			}
		});
		var uLen = unfixed.length;
		if (!uLen)
			return;
		var gapY = CH + 6;
		var gapX = CW + 8;
		var baseOffset = RH / 2 + 16;
		var availBelow = H - MARGIN - (routerItem.cy + baseOffset);
		var availAbove = (routerItem.cy - baseOffset) - MARGIN;
		var dir = (availBelow >= availAbove) ? 1 : -1;
		var availH = Math.max(CH, dir > 0 ? availBelow : availAbove);
		var maxRows = Math.max(1, Math.floor((availH + 6) / gapY));
		var maxCols = Math.max(1, Math.floor((W - 2 * MARGIN + 8) / gapX));
		var cols = (uLen <= 4) ? Math.min(2, uLen) : Math.min(maxCols, Math.max(2, Math.ceil(uLen / maxRows)));

		function hitsFixed(cx, cy, it) {
			for (var fi = 0; fi < fixedList.length; fi++) {
				var f = fixedList[fi];
				if (Math.abs(cx - f.cx) < (it.w + f.w) / 2 + 2 && Math.abs(cy - f.cy) < (it.h + f.h) / 2 + 2)
					return true;
			}
			return false;
		}

		var slotIdx = 0;
		for (var idx = 0; idx < uLen; idx++) {
			var it = unfixed[idx];
			var clamped = null;
			for (var tries = 0; tries < 40; tries++) {
				var curSlot = slotIdx++;
				var row = Math.floor(curSlot / cols);
				var col = curSlot % cols;
				var rowW = (cols - 1) * gapX + Math.max(CW, it.w);
				var baseCx = clampNum(routerItem.cx, MARGIN + rowW / 2, W - MARGIN - rowW / 2);
				var cx = baseCx + (col - (cols - 1) / 2) * gapX;
				var cy = routerItem.cy + dir * (baseOffset + CH / 2 + row * gapY);
				var cand = clampCenter(cx, cy, it);
				if (!hitsFixed(cand.x, cand.y, it)) {
					clamped = cand;
					break;
				}
				if (!clamped)
					clamped = cand;
			}
			it.cx = clamped.x;
			it.cy = clamped.y;
			it.x = Math.round(it.cx - it.w / 2);
			it.y = Math.round(it.cy - it.h / 2);
		}
	}
	allItems.forEach(function(item) {
		if (item.kind === 'router' || item.kind === 'client_more')
			return;
		var saved = positions[item.key];
		if (saved) {
			var clamped = clampCenter(saved.x * W, saved.y * H, item);
			item.cx = clamped.x;
			item.cy = clamped.y;
			item.fixed = true;
			item.x = Math.round(item.cx - item.w / 2);
			item.y = Math.round(item.cy - item.h / 2);
		}
	});
	routerItems.forEach(layoutAutoClients);
	allItems.forEach(function(item) {
		if (item.x === undefined || item.x === null) {
			item.cx = item.parentItem ? item.parentItem.cx : W / 2;
			item.cy = item.parentItem ? item.parentItem.cy : H / 2;
			item.x = Math.round(item.cx - item.w / 2);
			item.y = Math.round(item.cy - item.h / 2);
		}
	});

	function routerBottomLabel(item, isOnline, isRoot) {
		var rm = floorplan.roomAt(plan, item.cx / W, item.cy / H);
		var room = rm ? floorplan.roomDisplayName(rm) : '';
		var status;
		if (item.node.need_re_pair)
			status = _('Needs pairing');
		else if (!isOnline)
			status = _('Offline');
		else
			status = isRoot ? _('Controller') : _('Online');
		return room ? (room + ' · ' + status) : status;
	}

	function linkMetaForRouter(n, isOnline) {
		var st = backhaulStyle(n, isOnline);
		var meta = st.label;
		if (isOnline && !n.need_re_pair) {
			var spd = (n.backhaul_type === 'wired') ?
				formatSpeedShort(n.link_tx_mbps || n.link_rx_mbps) :
				formatWifiSpeedShort(n.link_tx_mbps || n.link_rx_mbps);
			if (n.backhaul_type === 'wired') {
				if (n.link_port_shared && !spd) {
					meta = n.backhaul_port ? ((_('via') + ' ') + n.backhaul_port + (' ' + _('Wired'))) : _('Wired Backhaul');
				} else {
					meta = (n.backhaul_port || _('Wired')) + (spd ? (' · ' + spd) : '');
				}
			} else if (n.backhaul_type === 'fttr') {
				meta = st.label;
			} else {
				meta = 'Wi-Fi' + (spd ? (' · ' + spd) : '');
				if (n.link_rssi_dbm !== null && n.link_rssi_dbm !== undefined && isFinite(Number(n.link_rssi_dbm)))
					meta += ' ' + Number(n.link_rssi_dbm).toFixed(0) + 'dBm';
			}
		}
		return { st: st, meta: meta };
	}

	/* ---- Links --------------------------------------------------------- */
	var edgeViews = [];
	edges.forEach(function(edge, edgeIdx) {
		var p = edge.parent, c = edge.child;
		var isRouterEdge = (c.kind === 'router');
		var bend = 0;
		if (isRouterEdge) {
			var ddx = c.cx - p.cx, ddy = c.cy - p.cy;
			var dist = Math.sqrt(ddx * ddx + ddy * ddy);
			bend = Math.min(48, Math.max(10, dist * 0.1));
			if (p === rootItem && ((edgeIdx % 2) === 1))
				bend = -bend;
		}

		if (isRouterEdge) {
			var rn = c.node;
			var rOnline = (rn.online !== false) && !rn.blocked;
			var lm = linkMetaForRouter(rn, rOnline);
			var st = lm.st;
			var linkMeta = lm.meta;
			var glowEl = null, flowEl = null;
			if (modern) {
				glowEl = svgEl('path', {
					'class': 'zmesh-tedge-glow',
					'fill': 'none',
					'stroke': rOnline ? 'var(--zmesh-accent)' : 'var(--zmesh-muted)',
					'stroke-width': 8,
					'stroke-opacity': rOnline ? 0.13 : 0.08,
					'stroke-linecap': 'round'
				});
				edgeHost.appendChild(glowEl);
			}
			var pathEl = svgEl('path', {
				'class': 'zmesh-tedge-main',
				'fill': 'none',
				'stroke': st.color,
				'stroke-width': modern ? (rOnline ? 2.6 : 2) : 2.2,
				'stroke-linecap': modern ? 'round' : null,
				'stroke-dasharray': st.dash
			});
			edgeHost.appendChild(pathEl);
			if (modern && rOnline) {
				flowEl = svgEl('path', {
					'class': 'zmesh-tedge-flow',
					'fill': 'none',
					'stroke': st.color,
					'stroke-width': 1.8,
					'stroke-linecap': 'round'
				});
				edgeHost.appendChild(flowEl);
			}
			var pillW = Math.min(modern ? 168 : 180, Math.max(72, approxTextPx(linkMeta, modern ? 10.2 : 10.8) + (modern ? 20 : 18)));
			var pillRect = svgEl('rect', {
				'x': 0, 'y': 0,
				'width': Math.round(pillW),
				'height': modern ? 21 : 22,
				'rx': modern ? 10.5 : 11,
				'fill': 'var(--zmesh-surface)',
				'stroke': st.color,
				'stroke-opacity': rOnline ? (modern ? '0.35' : '0.45') : '0.3',
				'stroke-width': 1.2,
				'filter': shadowsEnabled ? 'url(#zmeshFpShadow)' : null
			});
			var pillText = svgEl('text', {
				'x': 0, 'y': 0,
				'text-anchor': 'middle',
				'fill': rOnline ? (modern ? 'var(--zmesh-accent)' : 'var(--zmesh-text)') : 'var(--zmesh-muted)',
				'font-size': modern ? 10.5 : 11,
				'font-weight': modern ? 700 : 600,
				'pointer-events': 'none'
			}, [ linkMeta ]);
			edgeHost.appendChild(pillRect);
			edgeHost.appendChild(pillText);
			var er = {
				parent: p, child: c, pathEl: pathEl, glowEl: glowEl, flowEl: flowEl,
				pillRect: pillRect, pillText: pillText, pillW: Math.round(pillW),
				pillH: modern ? 21 : 22, bend: bend
			};
			er.layout = function() {
				var res = floorplanFreePath(er.parent.cx, er.parent.cy, er.child.cx, er.child.cy, er.bend);
				if (er.glowEl)
					er.glowEl.setAttribute('d', res.d);
				if (er.flowEl)
					er.flowEl.setAttribute('d', res.d);
				er.pathEl.setAttribute('d', res.d);
				er.pillRect.setAttribute('x', String(Math.round(res.mx - er.pillW / 2)));
				er.pillRect.setAttribute('y', String(Math.round(res.my - er.pillH / 2)));
				er.pillText.setAttribute('x', String(Math.round(res.mx)));
				er.pillText.setAttribute('y', String(Math.round(res.my + 3.6)));
			};
			edgeViews.push(er);
		} else {
			var isWiredCli = (c.kind === 'client' && c.client.conn_type === 'wired');
			var isLanCli = (c.kind === 'client' && c.client.conn_type === 'lan');
			var cliColor = isWiredCli ? 'var(--zmesh-ok)' : (isLanCli ? 'var(--zmesh-muted)' : 'var(--zmesh-accent)');
			var cliTitle = '';
			if (c.kind === 'client') {
				var cliSpd = isWiredCli ?
					formatSpeedShort(c.client.port_speed_mbps || c.client.tx_mbps || c.client.rx_mbps) :
					formatWifiSpeedShort(c.client.tx_mbps || c.client.rx_mbps);
				cliTitle = String(c.client.alias || c.client.hostname || c.client.ip || c.client.mac || '') +
					(cliSpd ? (' · ' + cliSpd) : '') +
					(c.client.signal !== null && c.client.signal !== undefined ? (' ' + c.client.signal + ' dBm') : '');
			} else {
				cliTitle = _('+%d more clients (click to view all)').format(c.moreCount);
			}
			var cliGlow = null;
			if (modern) {
				cliGlow = svgEl('path', {
					'class': 'zmesh-tedge-glow',
					'fill': 'none',
					'stroke': cliColor,
					'stroke-width': 5,
					'stroke-opacity': 0.09,
					'stroke-linecap': 'round'
				});
				edgeHost.appendChild(cliGlow);
			}
			var cliPath = svgEl('path', {
				'class': 'zmesh-tedge-cli',
				'fill': 'none',
				'stroke': cliColor,
				'stroke-opacity': modern ? (isLanCli ? '0.5' : '0.62') : (isLanCli ? '0.45' : '0.55'),
				'stroke-width': modern ? 1.8 : 1.5,
				'stroke-linecap': modern ? 'round' : null,
				'stroke-dasharray': (isWiredCli || isLanCli) ? null : (modern ? '5,4' : '4,3')
			}, [ svgEl('title', {}, [ cliTitle ]) ]);
			edgeHost.appendChild(cliPath);
			var ec = { parent: p, child: c, pathEl: cliPath, glowEl: cliGlow, bend: bend };
			ec.layout = function() {
				var res = floorplanFreePath(ec.parent.cx, ec.parent.cy, ec.child.cx, ec.child.cy, ec.bend);
				if (ec.glowEl)
					ec.glowEl.setAttribute('d', res.d);
				ec.pathEl.setAttribute('d', res.d);
			};
			edgeViews.push(ec);
		}
	});
	edgeViews.forEach(function(e) { e.layout(); });

	/* ---- Optional Wi-Fi coverage heat map ------------------------------ */
	function coveragePlacements() {
		var map = {};
		routerItems.forEach(function(router) {
			map[router.key] = { x: router.cx, y: router.cy };
			/* Display order and group snapshots don't locate a station.
			 * Use saved positions even for clients below the fold. */
			displayUnitsByRouter[router.key].forEach(function(it) {
				var pos = positions[it.key];
				if (it.kind !== 'client' || !it.client.mac || !pos || pos.auto)
					return;
				map['c:' + router.key + ':' + fpClientId(it.client)] = clampCenter(pos.x * W, pos.y * H, it);
			});
		});
		return map;
	}
	svg._zmeshCoveragePlacements = coveragePlacements;

	/* ---- Room highlight helpers ---------------------------------------- */
	var roomEls = Array.prototype.slice.call(svg.querySelectorAll('.zmesh-fp-roomfill, .zmesh-fp-roomhit'));
	function clearRoomHighlight() {
		roomEls.forEach(function(el) { el.classList.remove('is-drop-target'); });
	}
	function updateRoomHighlight(item) {
		var rm = floorplan.roomAt(plan, item.cx / W, item.cy / H);
		roomEls.forEach(function(el) {
			el.classList.toggle('is-drop-target', !!(rm && el.getAttribute('data-room-id') === rm.id));
		});
	}

	/* Room drag lives on the lower hit-rect layer while device cards sit on
	 * the upper node layer, so grabbing a room never moves a device and vice
	 * versa.  A short long-press opens the room actions menu. */
	var LONG_PRESS_MS = 420;
	var LONG_PRESS_TOUCH_MS = 560;
	function r1(v) { return Math.round(v * 10) / 10; }
	function attachRoomInteractions(hit) {
		var rid = hit.getAttribute('data-room-id');
		if (!rid)
			return;
		var startClientX = 0, startClientY = 0, startPt = null, startRect = null;
		var moved = false, active = false, timer = null, ghost = null;
		var pointerId = null, touchId = null, moveThreshold = 4, touchMode = false;
		hit.style.cursor = 'grab';
		hit.style.touchAction = 'none';
		function cancelTimer() {
			if (timer) {
				window.clearTimeout(timer);
				timer = null;
			}
		}
		function toSvg(clientX, clientY) {
			var p = svg.createSVGPoint();
			p.x = clientX; p.y = clientY;
			var m = svg.getScreenCTM();
			var pt = m ? p.matrixTransform(m.inverse()) : { x: clientX, y: clientY };
			/* Room hits, the preview and the saved delta all use plan coordinates. */
			return isoM ? unprojectIso(isoM, pt.x, pt.y) : pt;
		}
		function removeGhost() {
			if (ghost && ghost.parentNode)
				ghost.parentNode.removeChild(ghost);
			ghost = null;
		}
		function cleanup() {
			active = false;
			cancelTimer();
			if (pointerId != null) {
				try { hit.releasePointerCapture(pointerId); } catch (e) {}
				pointerId = null;
			}
			window.removeEventListener('pointermove', onPointerMove);
			window.removeEventListener('pointerup', onPointerUp);
			window.removeEventListener('pointercancel', onPointerUp);
			window.removeEventListener('touchstart', onExtraTouch, true);
			window.removeEventListener('touchmove', onTouchMove);
			window.removeEventListener('touchend', onTouchEnd);
			window.removeEventListener('touchcancel', onTouchEnd);
			window.removeEventListener('blur', onWindowBlur);
			hit.removeEventListener('lostpointercapture', onLostCapture);
			hit.classList.remove('is-dragging', 'is-longpress');
			svg.classList.remove('is-room-dragging');
			removeGhost();
		}
		function begin(clientX, clientY, isTouch) {
			active = true;
			touchMode = !!isTouch;
			moveThreshold = isTouch ? 8 : 4;
			startClientX = clientX;
			startClientY = clientY;
			startPt = toSvg(clientX, clientY);
			startRect = {
				x: Number(hit.getAttribute('x')),
				y: Number(hit.getAttribute('y')),
				w: Number(hit.getAttribute('width')),
				h: Number(hit.getAttribute('height'))
			};
			moved = false;
			cancelTimer();
			if (typeof opts.onRoomAction === 'function') {
				timer = window.setTimeout(function() {
					timer = null;
					if (active && !moved) {
						cleanup();
						opts.onRoomAction(rid, startPt.x / W, startPt.y / H);
					}
				}, isTouch ? LONG_PRESS_TOUCH_MS : LONG_PRESS_MS);
			}
		}
		function move(clientX, clientY) {
			if (!active)
				return;
			var dClient = Math.abs(clientX - startClientX) + Math.abs(clientY - startClientY);
			if (!moved && dClient < moveThreshold)
				return;
			if (!moved) {
				moved = true;
				cancelTimer();
				activeTopoDrag = { key: 'room:' + rid };
				hit.classList.add('is-dragging');
				svg.classList.add('is-room-dragging');
				ghost = svgEl('rect', {
					'class': 'zmesh-fp-room-drag-ghost',
					x: startRect.x, y: startRect.y,
					width: startRect.w, height: startRect.h, rx: 8
				});
				((typeof svg.querySelector === 'function' ? svg.querySelector('.zmesh-fp-iso-plane') : (svg.querySelectorAll('.zmesh-fp-iso-plane')[0] || null)) || svg).appendChild(ghost);
			}
			var cur = toSvg(clientX, clientY);
			var nx = r1(startRect.x + (cur.x - startPt.x));
			var ny = r1(startRect.y + (cur.y - startPt.y));
			hit.setAttribute('x', String(nx));
			hit.setAttribute('y', String(ny));
			ghost.setAttribute('x', String(nx));
			ghost.setAttribute('y', String(ny));
		}
		function finish(commit) {
			if (!active)
				return;
			cleanup();
			if (activeTopoDrag && activeTopoDrag.key === 'room:' + rid)
				activeTopoDrag = null;
			var dx = Number(hit.getAttribute('x')) - startRect.x;
			var dy = Number(hit.getAttribute('y')) - startRect.y;
			hit.setAttribute('x', String(startRect.x));
			hit.setAttribute('y', String(startRect.y));
			if (commit && moved && typeof opts.onRoomMoved === 'function' && (Math.abs(dx) > 1 || Math.abs(dy) > 1))
				opts.onRoomMoved(rid, dx, dy);
		}
		function onPointerMove(ev) {
			if (!active || touchMode || (pointerId != null && ev.pointerId != null && ev.pointerId !== pointerId))
				return;
			move(ev.clientX, ev.clientY);
			if (ev.cancelable)
				ev.preventDefault();
		}
		function onPointerUp(ev) {
			if (!active || touchMode || (ev.pointerId != null && pointerId != null && ev.pointerId !== pointerId))
				return;
			finish(ev.type === 'pointerup');
		}
		function onLostCapture(ev) {
			if (!active || touchMode || (ev && ev.pointerId != null && pointerId != null && ev.pointerId !== pointerId))
				return;
			finish(false);
		}
		function onWindowBlur() {
			if (active)
				finish(false);
		}
		function onDown(ev) {
			/* Chromium ignores touch-action on SVG child shapes, so touch drags
			 * are handled by non-passive touch listeners to stop scroll takeover. */
			if (ev.pointerType === 'touch')
				return;
			if (active || activeTopoDrag || (ev.button !== undefined && ev.button !== 0))
				return;
			pointerId = ev.pointerId != null ? ev.pointerId : null;
			begin(ev.clientX, ev.clientY, false);
			if (pointerId != null) {
				try { hit.setPointerCapture(pointerId); } catch (e) {}
			}
			window.addEventListener('pointermove', onPointerMove, { passive: false });
			window.addEventListener('pointerup', onPointerUp);
			window.addEventListener('pointercancel', onPointerUp);
			window.addEventListener('blur', onWindowBlur);
			hit.addEventListener('lostpointercapture', onLostCapture);
			if (ev.cancelable)
				ev.preventDefault();
		}
		/* A second finger anywhere cancels this single-touch gesture. A
		 * touchcancel or a different contact must never save the preview. */
		function onExtraTouch(ev) {
			if (ev.touches.length > 1)
				finish(false);
		}
		function onTouchStart(ev) {
			if (active || activeTopoDrag || !ev.touches || ev.touches.length !== 1)
				return;
			var t = ev.touches[0];
			touchId = t.identifier;
			begin(t.clientX, t.clientY, true);
			window.addEventListener('touchstart', onExtraTouch, true);
			window.addEventListener('touchmove', onTouchMove, { passive: false });
			window.addEventListener('touchend', onTouchEnd);
			window.addEventListener('touchcancel', onTouchEnd);
			window.addEventListener('blur', onWindowBlur);
			if (ev.cancelable)
				ev.preventDefault();
		}
		function onTouchMove(ev) {
			if (!active || !touchMode)
				return;
			if (ev.touches.length !== 1 || ev.touches[0].identifier !== touchId) {
				finish(false);
				return;
			}
			var t = ev.touches[0];
			move(t.clientX, t.clientY);
			if (ev.cancelable)
				ev.preventDefault();
		}
		function onTouchEnd(ev) {
			if (!active || !touchMode)
				return;
			finish(ev.type === 'touchend' && ev.touches.length === 0 &&
				ev.changedTouches.length === 1 && ev.changedTouches[0].identifier === touchId);
		}
		hit.addEventListener('pointerdown', onDown);
		hit.addEventListener('touchstart', onTouchStart, { passive: false });
		hit.addEventListener('dragstart', function(ev) { ev.preventDefault(); });
	}
	Array.prototype.slice.call(svg.querySelectorAll('.zmesh-fp-roomhit')).forEach(attachRoomInteractions);

	var pendingIcons = [];
	var nodeGroups = [];

	function setFloorFocus(item, on) {
		if (svg._fpFocusItem && svg._fpFocusItem !== item && on)
			setFloorFocus(svg._fpFocusItem, false);
		svg._fpFocusItem = on ? item : (svg._fpFocusItem === item ? null : svg._fpFocusItem);
		svg.classList.toggle('has-focus', !!svg._fpFocusItem);
		var focus = svg._fpFocusItem;
		if (!focus) {
			nodeGroups.forEach(function(e) { e.g.classList.remove('is-focus', 'is-dimmed'); });
			edgeViews.forEach(function(ev) {
				[ ev.pathEl, ev.glowEl, ev.flowEl ].forEach(function(el) {
					if (el)
						el.classList.remove('is-focus', 'is-dimmed');
				});
			});
			return;
		}
		var related = {};
		related[focus.key] = true;
		edges.forEach(function(edge) {
			if (edge.parent === focus || edge.child === focus) {
				related[edge.parent.key] = true;
				related[edge.child.key] = true;
			}
		});
		nodeGroups.forEach(function(e) {
			e.g.classList.toggle('is-focus', e.item === focus);
			e.g.classList.toggle('is-dimmed', !related[e.item.key]);
		});
		edgeViews.forEach(function(ev) {
			var onEdge = (ev.parent === focus || ev.child === focus);
			[ ev.pathEl, ev.glowEl, ev.flowEl ].forEach(function(el) {
				if (!el)
					return;
				el.classList.toggle('is-focus', onEdge);
				el.classList.toggle('is-dimmed', !onEdge);
			});
		});
	}

	function updateRouterRoomText(item) {
		if (!item._roomTextEl)
			return;
		var n = item.node;
		var isRootNode = (item === rootItem);
		var isOnline = isRootNode || ((n.online !== false) && !n.blocked);
		item._roomTextEl.textContent = truncPx(routerBottomLabel(item, isOnline, isRootNode), modern ? 102 : 96, modern ? 10.2 : 9.8);
		var rm = floorplan.roomAt(plan, item.cx / W, item.cy / H);
		if (item._g)
			item._g.setAttribute('data-room-id', rm ? rm.id : '');
	}

	var mergeHintG = null;
	var mergeOutlineEl = null;

	var dotTipG = null;

	function clearDotTip() {
		if (dotTipG && dotTipG.parentNode)
			dotTipG.parentNode.removeChild(dotTipG);
		dotTipG = null;
	}

	function showDotTip(cand, text) {
		clearDotTip();
		if (!text)
			return;
		var pw = Math.max(120, Math.round(approxTextPx(text, 10.2) + 20));
		var ph = 21;
		var box = itemScreenRect(cand);
		var anchorX = box.x + box.w - 9 * box.scale;
		var px = Math.round(clampNum(anchorX - pw / 2, MARGIN, W - MARGIN - pw));
		var py = Math.round(box.y - ph - 6 < MARGIN ? box.y + 22 * box.scale : box.y - ph - 6);
		dotTipG = svgEl('g', { 'class': 'zmesh-fp-dot-tip', 'pointer-events': 'none' }, [
			svgEl('rect', {
				'x': px, 'y': py, 'width': pw, 'height': ph, 'rx': 6,
				'fill': 'rgba(15,23,42,0.94)',
				'stroke': 'var(--zmesh-border-strong)', 'stroke-width': 1
			}),
			svgEl('text', {
				'x': px + Math.round(pw / 2), 'y': py + 14,
				'text-anchor': 'middle', 'fill': '#f8fafc',
				'font-size': 10.2, 'font-weight': 600
			}, [ text ])
		]);
		svg.appendChild(dotTipG);
	}

	function clearMergeHint() {
		if (mergeHintG && mergeHintG.parentNode)
			mergeHintG.parentNode.removeChild(mergeHintG);
		if (mergeOutlineEl && mergeOutlineEl.parentNode)
			mergeOutlineEl.parentNode.removeChild(mergeOutlineEl);
		mergeHintG = null;
		mergeOutlineEl = null;
	}

	function showMergeHint(cand) {
		clearMergeHint();
		var box = itemScreenRect(cand);
		mergeOutlineEl = svgEl('rect', {
			'class': 'zmesh-fp-merge-outline',
			'x': box.x - 3, 'y': box.y - 3, 'width': box.w + 6, 'height': box.h + 6,
			'rx': modern ? 13 : 9,
			'fill': 'var(--zmesh-accent-soft)', 'fill-opacity': '0.25',
			'stroke': 'var(--zmesh-accent)', 'stroke-width': 2,
			'stroke-dasharray': '5,3', 'pointer-events': 'none'
		});
		var lbl = fpText('Drop to merge', '松开合并');
		var pw = Math.max(64, Math.round(approxTextPx(lbl, 10.2) + 16));
		var ph = 19;
		var px = Math.round(clampNum(box.cx - pw / 2, MARGIN, W - MARGIN - pw));
		var py = Math.round(box.y - ph - 5 < MARGIN ? box.y + box.h + 5 : box.y - ph - 5);
		mergeHintG = svgEl('g', { 'class': 'zmesh-fp-merge-hint', 'pointer-events': 'none' }, [
			svgEl('rect', {
				'x': px, 'y': py, 'width': pw, 'height': ph, 'rx': 9.5,
				'fill': 'var(--zmesh-accent)', 'stroke': 'var(--zmesh-surface)', 'stroke-width': 1
			}),
			svgEl('text', {
				'x': px + Math.round(pw / 2), 'y': py + 13,
				'text-anchor': 'middle', 'fill': '#fff',
				'font-size': 10.2, 'font-weight': 700
			}, [ lbl ])
		]);
		svg.appendChild(mergeOutlineEl);
		svg.appendChild(mergeHintG);
	}

	function findMergeTarget(src) {
		if (src.kind !== 'client' && src.kind !== 'client_group')
			return null;
		var from = itemScreenRect(src);
		var best = null, bestD = 1e9;
		nodeGroups.forEach(function(e) {
			var cand = e.item;
			if (cand === src || (cand.kind !== 'client' && cand.kind !== 'client_group'))
				return;
			var to = itemScreenRect(cand);
			var dx = Math.abs(from.cx - to.cx), dy = Math.abs(from.cy - to.cy);
			if (dx < to.w * 0.55 && dy < to.h * 0.65) {
				var d = dx * dx + dy * dy;
				if (d < bestD) {
					bestD = d;
					best = cand;
				}
			}
		});
		return best;
	}

	function attachFloorInteractions(g, item, clickHandler) {
		g.addEventListener('click', function(ev) {
			if (item.justDragged) {
				item.justDragged = false;
				ev.preventDefault();
				return;
			}
			if (typeof clickHandler === 'function')
				clickHandler(ev);
		});
		if (typeof window === 'undefined' || typeof window.addEventListener !== 'function')
			return;
		g.style.cursor = 'grab';
		g.style.touchAction = 'none';
		g.addEventListener('pointerenter', function() { if (!activeTopoDrag) setFloorFocus(item, true); });
		g.addEventListener('pointerleave', function() { if (!activeTopoDrag) setFloorFocus(item, false); });
		g.addEventListener('pointerdown', function(ev) {
			if (activeTopoDrag || (ev.button !== undefined && ev.button !== 0))
				return;
			var ctm = svg.getScreenCTM();
			if (!ctm)
				return;
			clearDotTip();
			setFloorFocus(item, false);
			var startClientX = ev.clientX, startClientY = ev.clientY;
			var pt = svg.createSVGPoint();
			pt.x = ev.clientX; pt.y = ev.clientY;
			var invCtm = (typeof ctm.inverse === 'function') ? ctm.inverse() : null;
			var start = invCtm ? pt.matrixTransform(invCtm) : { x: ev.clientX, y: ev.clientY };
			var startCx = item.cx, startCy = item.cy;
			var moved = false, finished = false;
			var mergeTarget = null;
			var rafId = null, pendingMove = false, lastClientX = 0, lastClientY = 0;
			activeTopoDrag = { key: item.key, item: item };
			if (ev.pointerId != null) {
				try { if (typeof g.setPointerCapture === 'function') g.setPointerCapture(ev.pointerId); } catch (e) {}
			}

			function toSvg(clientX, clientY) {
				var p2 = svg.createSVGPoint();
				p2.x = clientX; p2.y = clientY;
				return invCtm ? p2.matrixTransform(invCtm) : { x: clientX, y: clientY };
			}
			function applyMove(clientX, clientY) {
				var dxPx = clientX - startClientX, dyPx = clientY - startClientY;
				if (!moved && (Math.abs(dxPx) + Math.abs(dyPx)) < 4)
					return;
				moved = true;
				item.justDragged = true;
				g.classList.add('is-dragging');
				var cur = toSvg(clientX, clientY);
				var sdx = cur.x - start.x, sdy = cur.y - start.y;
				var pdx = sdx, pdy = sdy;
				if (isoMode && isoM) {
					var det = isoM.a * isoM.d - isoM.b * isoM.c;
					if (det) {
						pdx = (isoM.d * sdx - isoM.c * sdy) / det;
						pdy = (-isoM.b * sdx + isoM.a * sdy) / det;
					}
				}
				var clamped = clampCenter(startCx + pdx, startCy + pdy, item);
				item.cx = clamped.x;
				item.cy = clamped.y;
				item.x = Math.round(item.cx - item.w / 2);
				item.y = Math.round(item.cy - item.h / 2);
				if (item.kind === 'router') {
					layoutAutoClients(item);
					item.childrenClients.forEach(function(ch) {
						if (!ch.fixed) {
							ch._autoBaseCx = ch.cx;
							ch._autoBaseCy = ch.cy;
						}
					});
					updateRouterRoomText(item);
				} else {
					var mt = findMergeTarget(item);
					if (mt !== mergeTarget) {
						mergeTarget = mt;
						if (mt)
							showMergeHint(mt);
						else
							clearMergeHint();
					}
				}
				if (svg._zmeshSyncIso)
					svg._zmeshSyncIso(item);
				else
					g.setAttribute('transform', 'translate(' + item.x + ',' + item.y + ')');
				updateRoomHighlight(item);
				edgeViews.forEach(function(e2) { e2.layout(); });
			}
			function flushDrag() {
				rafId = null;
				if (finished || !pendingMove)
					return;
				pendingMove = false;
				applyMove(lastClientX, lastClientY);
			}
			function onMove(ev2) {
				if (!sameDragPointer(ev, ev2))
					return;
				lastClientX = ev2.clientX;
				lastClientY = ev2.clientY;
				pendingMove = true;
				if (rafId === null)
					rafId = scheduleFrame(flushDrag);
				if (ev2.cancelable)
					ev2.preventDefault();
			}
			function onEnd(ev2) {
				if (finished || (ev2.type !== 'blur' && !sameDragPointer(ev, ev2)))
					return;
				if (ev2.type === 'lostpointercapture' && ev2.target !== g)
					return;
				finished = true;
				cancelFrame(rafId);
				rafId = null;
				window.removeEventListener('pointermove', onMove);
				window.removeEventListener('pointerup', onEnd);
				window.removeEventListener('pointercancel', onEnd);
				window.removeEventListener('blur', onEnd);
				g.removeEventListener('lostpointercapture', onEnd);
				if (ev && typeof g.releasePointerCapture === 'function' && ev.pointerId != null) {
					try { g.releasePointerCapture(ev.pointerId); } catch (e) {}
				}
				/* Flush the latest pointer position on normal pointerup. */
				if (ev2.type === 'pointerup' && pendingMove)
					applyMove(lastClientX, lastClientY);
				pendingMove = false;
				g.classList.remove('is-dragging');
				clearRoomHighlight();
				clearMergeHint();
				if (activeTopoDrag && activeTopoDrag.key === item.key)
					activeTopoDrag = null;
				var commit = ev2.type === 'pointerup' && moved;
				if (commit && mergeTarget) {
					var merged = mergeFpItems(plan.id, item, mergeTarget, W, H, allItems);
					if (merged) {
						if (typeof ui !== 'undefined' && ui && typeof ui.addTimeLimitedNotification === 'function')
							ui.addTimeLimitedNotification(null, E('p', {}, [ fpText('Merged into "%s" (%d clients)', '已合并为「%s」（%d 台终端）').format(merged.name, merged.members.length) ]), 2600, 'notice');
						if (typeof opts.onGroupsChanged === 'function') {
							opts.onGroupsChanged();
						} else if (svg.parentNode) {
							var nextSvg = renderFloorplanTopologySvg(list, onSelectNode, opts);
							svg.parentNode.replaceChild(nextSvg, svg);
						}
						window.setTimeout(function() { item.justDragged = false; }, 120);
						return;
					}
				}
				if (commit) {
					positions[item.key] = {
						x: Math.round((item.cx / W) * 10000) / 10000,
						y: Math.round((item.cy / H) * 10000) / 10000
					};
					item.fixed = true;
					floorplan.saveDevicePositions(positions, plan.id);
					if (item.kind === 'router')
						updateRouterRoomText(item);
					if (opts.onPlacementChanged)
						opts.onPlacementChanged();
					if (svg._zmeshSyncIso)
						svg._zmeshSyncIso();
					if (svg._zmeshPlaceRoomLabels)
						svg._zmeshPlaceRoomLabels();
					edgeViews.forEach(function(e2) { e2.layout(); });
					window.setTimeout(function() { item.justDragged = false; }, 120);
				} else if (moved) {
					item.cx = startCx;
					item.cy = startCy;
					item.x = Math.round(item.cx - item.w / 2);
					item.y = Math.round(item.cy - item.h / 2);
					if (item.kind === 'router') {
						layoutAutoClients(item);
						item.childrenClients.forEach(function(ch) {
							if (!ch.fixed) {
								ch._autoBaseCx = ch.cx;
								ch._autoBaseCy = ch.cy;
							}
						});
						updateRouterRoomText(item);
					}
					if (svg._zmeshSyncIso)
						svg._zmeshSyncIso();
					edgeViews.forEach(function(e2) { e2.layout(); });
					window.setTimeout(function() { item.justDragged = false; }, 120);
				}
			}
			window.addEventListener('pointermove', onMove, { passive: false });
			window.addEventListener('pointerup', onEnd);
			window.addEventListener('pointercancel', onEnd);
			window.addEventListener('blur', onEnd);
			g.addEventListener('lostpointercapture', onEnd);
			if (ev.cancelable)
				ev.preventDefault();
		});
		g.addEventListener('dragstart', function(ev) { ev.preventDefault(); });
	}

	/* ---- Nodes --------------------------------------------------------- */
	var orderedNodes = allItems.filter(function(it) { return it.kind !== 'router'; })
		.concat(allItems.filter(function(it) { return it.kind === 'router'; }));

	orderedNodes.forEach(function(item) {
		var g = null;
		if (item.kind === 'router') {
			var n = item.node;
			var isRootNode = (item === rootItem);
			var isOnline = isRootNode || ((n.online !== false) && !n.blocked);
			var stroke = isRootNode ? 'var(--zmesh-accent)' : backhaulStyle(n, isOnline).color;
			var titleStr = truncPx(n.alias || n.hostname || n.node_id, modern ? 102 : 98, modern ? 12.8 : 12);
			var oemRealName = (n.proto && isOemStockProto(n.proto)) ?
				(protoTag(n) + (n.oem_name && n.oem_name !== protoTag(n) ? (' · ' + n.oem_name) : '')) :
				(n.oem_name || n.model || protoTag(n));
			var oemStr = truncPx(oemRealName, modern ? 100 : 100, modern ? 9.8 : 9.6);
			var dotFill = n.blocked ? 'var(--zmesh-err)' : (isOnline ? 'var(--zmesh-ok)' : 'var(--zmesh-muted)');
			var bottomFill = n.need_re_pair ? 'var(--zmesh-warn)' : (isOnline ? (isRootNode ? 'var(--zmesh-accent)' : 'var(--zmesh-ok)') : 'var(--zmesh-muted)');
			var roomText = truncPx(routerBottomLabel(item, isOnline, isRootNode), modern ? 102 : 96, modern ? 10.2 : 9.8);
			var iconImg;
			var children;
			if (modern) {
				iconImg = svgEl('image', {
					'x': 19, 'y': 21, 'width': 26, 'height': 26,
					'preserveAspectRatio': 'xMidYMid meet'
				});
				var bottomEl = svgEl('text', {
					'x': 61, 'y': 57,
					'fill': bottomFill,
					'font-size': 10.2,
					'font-weight': 700,
					'class': 'zmesh-fp-roomtxt'
				}, [ roomText ]);
				item._roomTextEl = bottomEl;
				children = [
					svgEl('rect', {
						'x': 0, 'y': 0, 'width': item.w, 'height': item.h, 'rx': 17,
						'fill': isOnline ? 'var(--zmesh-surface)' : 'var(--zmesh-surface-alt)',
						'stroke': stroke,
						'stroke-width': isRootNode ? 2.4 : 1.5,
						'stroke-dasharray': isOnline ? null : '6,4',
						'filter': shadowsEnabled ? 'url(#zmeshFpShadow)' : null
					}),
					svgEl('rect', {
						'x': 11, 'y': 14, 'width': 40, 'height': 40, 'rx': 12,
						'fill': isOnline ? 'var(--zmesh-accent-soft)' : 'var(--zmesh-surface)',
						'stroke': isRootNode ? 'var(--zmesh-accent)' : 'var(--zmesh-border)',
						'stroke-opacity': isRootNode ? '0.35' : '0.8',
						'stroke-width': 1
					}),
					iconImg,
					svgEl('text', {
						'x': 61, 'y': 25,
						'fill': isOnline ? 'var(--zmesh-text)' : 'var(--zmesh-muted)',
						'font-size': 12.8, 'font-weight': 800, 'letter-spacing': '-0.01em'
					}, [ titleStr ]),
					svgEl('text', {
						'x': 61, 'y': 41,
						'fill': 'var(--zmesh-muted)',
						'font-size': 9.8
					}, [ oemStr ]),
					bottomEl,
					svgEl('rect', {
						'x': 16, 'y': item.h - 4, 'width': item.w - 32, 'height': 3, 'rx': 1.5,
						'fill': isRootNode ? 'var(--zmesh-accent)' : (isOnline ? stroke : 'transparent'),
						'opacity': isRootNode ? 0.85 : 0.4
					}),
					isOnline ? svgEl('circle', {
						'class': 'zmesh-status-pulse',
						'cx': item.w - 15, 'cy': 16, 'r': 6,
						'fill': dotFill
					}) : null,
					svgEl('circle', {
						'cx': item.w - 15, 'cy': 16, 'r': 4.2,
						'fill': dotFill
					}, [ svgEl('title', {}, [ n.blocked ? _('Node Isolated') : (isOnline ? _('Online') : _('Offline')) ]) ])
				];
			} else {
				iconImg = svgEl('image', {
					'x': 13, 'y': item.h / 2 - 12, 'width': 24, 'height': 24,
					'preserveAspectRatio': 'xMidYMid meet'
				});
				var bottomElC = svgEl('text', {
					'x': 49, 'y': 53,
					'fill': bottomFill,
					'font-size': 9.8,
					'font-weight': 600,
					'class': 'zmesh-fp-roomtxt'
				}, [ roomText ]);
				item._roomTextEl = bottomElC;
				children = [
					svgEl('rect', {
						'x': 0, 'y': 0, 'width': item.w, 'height': item.h, 'rx': 10,
						'fill': isOnline ? 'var(--zmesh-surface)' : 'var(--zmesh-surface-alt)',
						'stroke': stroke,
						'stroke-width': isRootNode ? 2.2 : 1.6,
						'stroke-dasharray': isOnline ? null : '5,4'
					}),
					svgEl('rect', {
						'x': 8, 'y': item.h / 2 - 18, 'width': 34, 'height': 34, 'rx': 8,
						'fill': isOnline ? 'var(--zmesh-surface)' : 'var(--zmesh-surface-alt)',
						'stroke': 'var(--zmesh-border)', 'stroke-width': 1
					}),
					iconImg,
					svgEl('text', {
						'x': 49, 'y': 24,
						'fill': isOnline ? 'var(--zmesh-text)' : 'var(--zmesh-muted)',
						'font-size': 12, 'font-weight': 700
					}, [ titleStr ]),
					svgEl('text', {
						'x': 49, 'y': 38,
						'fill': 'var(--zmesh-muted)',
						'font-size': 9.6
					}, [ oemStr ]),
					bottomElC,
					svgEl('circle', {
						'cx': item.w - 12, 'cy': 13, 'r': 4,
						'fill': dotFill
					}, [ svgEl('title', {}, [ isOnline ? _('Online') : _('Offline') ]) ])
				];
			}
			var initRouter = resolveRouterInitialIcon(n);
			pendingIcons.push({ el: iconImg, mac: n.al_mac || n.br_mac || '', opts: { isRouter: true }, fallback: initRouter.fallback });
			setSvgImageHref(iconImg, initRouter.src, initRouter.fallback);
			g = svgEl('g', {
				'class': 'zmesh-topo-node zmesh-topo-node-router zmesh-fp-node' + (isRootNode ? ' is-root' : '') + (isOnline ? '' : ' is-offline'),
				'transform': 'translate(' + item.x + ',' + item.y + ')',
				'data-node-key': item.key
			}, [ svgEl('title', {}, [ String(n.alias || n.hostname || n.node_id) ]) ].concat(children));
			var rm = floorplan.roomAt(plan, item.cx / W, item.cy / H);
			if (rm)
				g.setAttribute('data-room-id', rm.id);
			item._g = g;
		} else if (item.kind === 'client') {
			var cli = item.client;
			var pNode = item.parentNode;
			var dispCli = cli.alias || cli.hostname || cli.ip || cli.mac || _('Client Device');
			var cName = truncStr(dispCli, modern ? 11 : 11);
			var cSub = truncStr((cli.ip || cli.mac || '').toUpperCase(), modern ? 14 : 14);
			var cliColorDot = fpClientDotColor(cli);
			var cliDotLabel = fpClientDotLabel(cli);
			var cliDotEl = svgEl('circle', {
				'class': 'zmesh-fp-cli-dot',
				'cx': item.w - 9, 'cy': 10, 'r': 2.9,
				'fill': cliColorDot
			}, [ svgEl('title', {}, [ cliDotLabel ]) ]);
			var cliImg, cKids;
			if (modern) {
				cliImg = svgEl('image', {
					'x': 12, 'y': item.h / 2 - 8, 'width': 16, 'height': 16,
					'preserveAspectRatio': 'xMidYMid meet'
				});
				cKids = [
					svgEl('rect', {
						'x': 0, 'y': 0, 'width': item.w, 'height': item.h, 'rx': 11,
						'fill': 'var(--zmesh-surface)',
						'stroke': 'var(--zmesh-border-soft, var(--zmesh-border))',
						'stroke-width': 1.1,
						'filter': shadowsEnabled ? 'url(#zmeshFpShadow)' : null
					}),
					svgEl('rect', {
						'x': 7, 'y': item.h / 2 - 13, 'width': 26, 'height': 26, 'rx': 8,
						'fill': 'var(--zmesh-accent-soft)',
						'stroke': 'var(--zmesh-border)', 'stroke-opacity': '0.6', 'stroke-width': 1
					}),
					cliImg,
					svgEl('text', {
						'x': 38, 'y': 16.5,
						'fill': 'var(--zmesh-text)', 'font-size': 10.4, 'font-weight': 700
					}, [ cName ]),
					svgEl('text', {
						'x': 38, 'y': 29,
						'fill': 'var(--zmesh-muted)', 'font-size': 8.2,
						'font-family': 'var(--zmesh-mono)'
					}, [ cSub ]),
					cliDotEl
				];
			} else {
				cliImg = svgEl('image', {
					'x': 10, 'y': item.h / 2 - 8, 'width': 16, 'height': 16,
					'preserveAspectRatio': 'xMidYMid meet'
				});
				cKids = [
					svgEl('rect', {
						'x': 0, 'y': 0, 'width': item.w, 'height': item.h, 'rx': 7,
						'fill': 'var(--zmesh-surface)',
						'stroke': 'var(--zmesh-border-strong)', 'stroke-width': 1.1
					}),
					svgEl('rect', {
						'x': 6, 'y': item.h / 2 - 12, 'width': 24, 'height': 24, 'rx': 6,
						'fill': 'var(--zmesh-surface)',
						'stroke': 'var(--zmesh-border)', 'stroke-width': 1
					}),
					cliImg,
					svgEl('text', {
						'x': 34, 'y': 15.5,
						'fill': 'var(--zmesh-text)', 'font-size': 10, 'font-weight': 600
					}, [ cName ]),
					svgEl('text', {
						'x': 34, 'y': 27.5,
						'fill': 'var(--zmesh-muted)', 'font-size': 8,
						'font-family': 'var(--zmesh-mono)'
					}, [ cSub ]),
					cliDotEl
				];
			}
			setSvgImageHref(cliImg, ouiIconUrl('computer.svg'), FALLBACK_CLIENT_SVG);
			pendingIcons.push({ el: cliImg, mac: cli.mac || '', opts: { isRouter: false }, fallback: FALLBACK_CLIENT_SVG });
			g = svgEl('g', {
				'class': 'zmesh-topo-node zmesh-topo-node-client zmesh-fp-node',
				'transform': 'translate(' + item.x + ',' + item.y + ')',
				'data-node-key': item.key
			}, [ svgEl('title', {}, [ String(dispCli) ]) ].concat(cKids));
			item._g = g;
		} else if (item.kind === 'client_group') {
			var grp = item.group;
			var gDisp = truncPx(grp.name, modern ? 66 : 62, modern ? 10.2 : 9.8);
			var gSub = item.offlineIds.length ?
				fpText('%d/%d clients', '%d/%d台终端').format(item.onlineCount, item.totalCount) :
				fpText('%d clients', '%d台终端').format(item.totalCount);
			var gDotInfo = fpGroupDotInfo(item.onlineEntries, item.offlineIds.length);
			var gTip = grp.name + ' (' + gDotInfo.tip + ')';
			var gImg = svgEl('image', {
				'x': modern ? 12 : 10, 'y': item.h / 2 - 8, 'width': 16, 'height': 16,
				'preserveAspectRatio': 'xMidYMid meet'
			});
			setSvgImageHref(gImg, FALLBACK_GROUP_SVG, FALLBACK_GROUP_SVG);
			var gDotG = svgEl('g', {
				'class': 'zmesh-fp-group-dot',
				'data-dot-tip': gDotInfo.tip
			}, [
				svgEl('title', {}, [ gDotInfo.tip ]),
				svgEl('circle', { 'cx': item.w - 9, 'cy': 10, 'r': 9, 'fill': 'transparent' }),
				svgEl('circle', {
					'class': 'zmesh-fp-group-dot-fill',
					'cx': item.w - 9, 'cy': 10, 'r': 3.2,
					'fill': gDotInfo.color,
					'stroke': 'var(--zmesh-surface)', 'stroke-width': 1
				})
			]);
			(function(it, dotEl, tipTxt) {
				dotEl.addEventListener('pointerenter', function() {
					if (!activeTopoDrag)
						showDotTip(it, tipTxt);
				});
				dotEl.addEventListener('pointerleave', clearDotTip);
			})(item, gDotG, gDotInfo.tip);
			var gKids = [
				svgEl('rect', {
					'x': 3, 'y': -3, 'width': item.w, 'height': item.h, 'rx': modern ? 11 : 7,
					'fill': 'var(--zmesh-surface-alt)',
					'stroke': 'var(--zmesh-accent)', 'stroke-opacity': '0.32',
					'stroke-width': 1, 'stroke-dasharray': '3,2'
				}),
				svgEl('rect', {
					'x': 0, 'y': 0, 'width': item.w, 'height': item.h, 'rx': modern ? 11 : 7,
					'fill': 'var(--zmesh-surface)',
					'stroke': 'var(--zmesh-accent)', 'stroke-opacity': '0.62',
					'stroke-width': 1.35,
					'filter': shadowsEnabled ? 'url(#zmeshFpShadow)' : null
				}),
				svgEl('rect', {
					'x': modern ? 7 : 6, 'y': item.h / 2 - (modern ? 13 : 12),
					'width': modern ? 26 : 24, 'height': modern ? 26 : 24, 'rx': modern ? 8 : 6,
					'fill': 'var(--zmesh-accent-soft)',
					'stroke': 'var(--zmesh-accent)', 'stroke-opacity': '0.28', 'stroke-width': 1
				}),
				gImg,
				svgEl('text', {
					'x': modern ? 38 : 34, 'y': modern ? 16.5 : 15.5,
					'fill': 'var(--zmesh-text)', 'font-size': modern ? 10.2 : 9.8, 'font-weight': 700
				}, [ gDisp ]),
				svgEl('text', {
					'x': modern ? 38 : 34, 'y': modern ? 29 : 27.5,
					'fill': 'var(--zmesh-muted)', 'font-size': modern ? 8.4 : 8
				}, [ gSub ]),
				gDotG
			];
			g = svgEl('g', {
				'class': 'zmesh-topo-node zmesh-topo-node-group zmesh-fp-node',
				'transform': 'translate(' + item.x + ',' + item.y + ')',
				'data-node-key': item.key
			}, [ svgEl('title', {}, [ gTip ]) ].concat(gKids));
			item._g = g;
		} else if (item.kind === 'client_more') {
			var moreLabel = item.toggleLabel || fpText('+%d clients · Expand', '+ %d 台终端 · 展开').format(item.moreCount);
			g = svgEl('g', {
				'class': 'zmesh-topo-node zmesh-topo-node-more zmesh-fp-node',
				'transform': 'translate(' + item.x + ',' + item.y + ')',
				'data-node-key': item.key
			}, [
				svgEl('title', {}, [ item.toggleTitle || moreLabel ]),
				svgEl('rect', {
					'x': 0, 'y': 0, 'width': item.w, 'height': item.h, 'rx': 11,
					'fill': 'var(--zmesh-accent-soft)',
					'stroke': 'var(--zmesh-accent)', 'stroke-opacity': '0.42',
					'stroke-width': 1.2, 'stroke-dasharray': '5,4'
				}),
				svgEl('text', {
					'x': Math.round(item.w / 2), 'y': item.h / 2 + 3.5,
					'text-anchor': 'middle',
					'fill': 'var(--zmesh-accent)',
					'font-size': modern ? 10.4 : 10, 'font-weight': 700
				}, [ moreLabel ])
			]);
			item._g = g;
		}
		if (!g)
			return;
		svg.appendChild(g);
		nodeGroups.push({ item: item, g: g });
		var selectTarget = (item.kind === 'router') ? item.node : item.parentNode;
		if (item.kind === 'client_more') {
			g.style.cursor = 'pointer';
			g.addEventListener('pointerenter', function() { if (!activeTopoDrag) setFloorFocus(item, true); });
			g.addEventListener('pointerleave', function() { if (!activeTopoDrag) setFloorFocus(item, false); });
			g.addEventListener('click', function(ev) {
				ev.stopPropagation();
				var nextExp = !item.expanded;
				setFpExpanded(plan.id, item.parentItem.key, nextExp);
				if (typeof opts.onToggleClients === 'function') {
					opts.onToggleClients(item.parentNode, nextExp);
				} else if (svg.parentNode) {
					var nextSvg = renderFloorplanTopologySvg(list, onSelectNode, opts);
					svg.parentNode.replaceChild(nextSvg, svg);
				}
			});
		} else if (item.kind === 'client_group') {
			attachFloorInteractions(g, item, function() {
				if (typeof opts.onSelectGroup === 'function')
					opts.onSelectGroup(item);
				else if (typeof onSelectNode === 'function')
					onSelectNode(selectTarget);
			});
		} else {
			attachFloorInteractions(g, item, function() {
				if (typeof onSelectNode === 'function')
					onSelectNode(selectTarget);
			});
		}
	});

	if (pendingIcons.length) {
		ensureOUI().then(function(oui) {
			if (!oui)
				return;
			pendingIcons.forEach(function(entry) {
				resolveSvgViaOUI(oui, entry);
			});
		});
	}

	svg.__fpLayoutSnapshot = { planId: plan.id, W: W, H: H, items: allItems };
	var fpZoom = 1;
	try {
		var savedZ = Number(window.sessionStorage && window.sessionStorage.getItem('zmesh.fp.zoom.v1'));
		if (isFinite(savedZ) && savedZ >= 0.8 && savedZ <= 2.4)
			fpZoom = Math.round(savedZ * 100) / 100;
	} catch (e) {}
	svg._zmeshZoom = fpZoom;

	function applyZoomStyle(z) {
		if (!svg || !svg.style)
			return;
		if (z > 1.001) {
			svg.style.width = Math.round(z * 100) + '%';
			svg.style.maxWidth = 'none';
		} else if (z < 0.999) {
			svg.style.width = Math.round(z * 100) + '%';
			svg.style.maxWidth = '100%';
		} else {
			svg.style.width = '';
			svg.style.maxWidth = '';
		}
	}

	/* Cards stay upright and keep their size as the plan zooms. Use the
	 * same SVG bounds for rendering, hit testing and screen overlays. */
	function itemScreenRect(it, cx, cy) {
		if (cx == null) cx = it.cx;
		if (cy == null) cy = it.cy;
		var base = (isoMode && isoM) ? (it.kind === 'router' ? 0.84 : 0.78) : 1;
		var sc = Math.round((base / (svg._zmeshZoom || 1)) * 1000) / 1000;
		var rw = (it.w || 120) * sc, rh = (it.h || 48) * sc;
		var sp = (isoMode && isoM) ? floorplan.projectPoint(isoM, cx, cy) : { x: cx, y: cy };
		return { x: sp.x - rw / 2, y: sp.y - rh / 2, w: rw, h: rh, cx: sp.x, cy: sp.y, scale: sc };
	}

	function resolveScreenOverlaps(z, draggingItem) {
		var placed = [];
		var gap = 6 / (z || 1);
		function overlapArea(a, b) {
			var ox = Math.min(a.x + a.w + gap, b.x + b.w) - Math.max(a.x - gap, b.x);
			var oy = Math.min(a.y + a.h + gap, b.y + b.h) - Math.max(a.y - gap, b.y);
			return (ox > 0 && oy > 0) ? ox * oy : 0;
		}
		/* Anchor routers, manually placed items, and any actively dragged item first. */
		nodeGroups.forEach(function(ng) {
			var it = ng && ng.item;
			if (!it || typeof it.cx !== 'number' || typeof it.cy !== 'number')
				return;
			if (it.kind === 'router' || it.fixed || it === draggingItem)
				placed.push(itemScreenRect(it));
		});
		var changed = false;
		nodeGroups.forEach(function(ng) {
			var it = ng && ng.item;
			if (!it || typeof it.cx !== 'number' || typeof it.cy !== 'number')
				return;
			if (it.kind === 'router' || it.fixed || it === draggingItem)
				return;
			if (it._autoBaseCx == null) {
				it._autoBaseCx = it.cx;
				it._autoBaseCy = it.cy;
			}
			var baseCx = it._autoBaseCx, baseCy = it._autoBaseCy;
			var r0 = itemScreenRect(it, baseCx, baseCy);
			var rw = r0.w, rh = r0.h;
			var hit0 = 0;
			for (var pi = 0; pi < placed.length; pi++) hit0 += overlapArea(r0, placed[pi]);
			var bestCx = baseCx, bestCy = baseCy, bestRect = r0;
			if (hit0 > 0) {
				var bestCost = hit0 * 1000;
				var stepX = Math.max(22, rw * 0.62), stepY = Math.max(18, rh * 0.78);
				for (var ring = 1; ring <= 6 && bestCost > 0; ring++) {
					var dirs = 12 + ring * 4;
					for (var di = 0; di < dirs; di++) {
						var ang = (Math.PI * 2 * di) / dirs;
						var candSx = r0.cx + Math.cos(ang) * stepX * ring;
						var candSy = r0.cy + Math.sin(ang) * stepY * ring;
						if (candSx - rw / 2 < 8 || candSx + rw / 2 > W - 8 || candSy - rh / 2 < 8 || candSy + rh / 2 > H - 8)
							continue;
						var planPt = (isoMode && isoM) ? unprojectIso(isoM, candSx, candSy) : { x: candSx, y: candSy };
						var clamped = clampCenter(planPt.x, planPt.y, it);
						var cr = itemScreenRect(it, clamped.x, clamped.y);
						var ov = 0;
						for (var pj = 0; pj < placed.length; pj++) ov += overlapArea(cr, placed[pj]);
						var dist = Math.hypot(cr.cx - r0.cx, cr.cy - r0.cy);
						var cost = ov * 1000 + dist;
						if (cost < bestCost) {
							bestCost = cost;
							bestCx = clamped.x;
							bestCy = clamped.y;
							bestRect = cr;
							if (ov === 0 && ring <= 2)
								break;
						}
					}
				}
			}
			if (Math.abs(it.cx - bestCx) > 0.2 || Math.abs(it.cy - bestCy) > 0.2) {
				it.cx = bestCx;
				it.cy = bestCy;
				it.x = Math.round(it.cx - it.w / 2);
				it.y = Math.round(it.cy - it.h / 2);
				changed = true;
			}
			placed.push(bestRect);
		});
		return changed;
	}

	function syncIsoPositions(draggingItem) {
		var z = svg._zmeshZoom || 1;
		var layoutChanged = false;
		if (!draggingItem)
			layoutChanged = resolveScreenOverlaps(z, null);
		nodeGroups.forEach(function(ng) {
			var it = ng && ng.item, el = ng && ng.g;
			if (!it || !el || typeof it.cx !== 'number' || typeof it.cy !== 'number')
				return;
			var box = itemScreenRect(it);
			el.setAttribute('display', 'inline');
			var transform = 'translate(' + Math.round(box.x * 10) / 10 + ',' + Math.round(box.y * 10) / 10 + ')';
			if (box.scale !== 1)
				transform += ' scale(' + box.scale + ')';
			el.setAttribute('transform', transform);
		});
		if (layoutChanged)
			edgeViews.forEach(function(e2) { e2.layout(); });
	}
	svg._zmeshSyncIso = syncIsoPositions;

	var labelLayer = (typeof svg.querySelector === 'function' ? svg.querySelector('.zmesh-fp-label-layer') : (svg.querySelectorAll('.zmesh-fp-label-layer')[0] || null));
	if (labelLayer) {
		if (typeof labelLayer.setAttribute === 'function')
			labelLayer.setAttribute('pointer-events', 'none');
		var placeRoomLabels = function() {
			var obstacles = [];
			nodeGroups.forEach(function(ng) {
				var it = ng && ng.item;
				if (it && typeof it.cx === 'number' && typeof it.cy === 'number') {
					var box = itemScreenRect(it);
					obstacles.push({ x: box.x - 3, y: box.y - 3,
						w: box.w + 6, h: box.h + 6, weight: it.kind === 'router' ? 5 : 2 });
				}
			});
			var labelAnchor = (isoMode && edgeHost && edgeHost.parentNode === svg)
				? edgeHost
				: ((typeof svg.querySelector === 'function' ? svg.querySelector('.zmesh-fp-rooms') : (svg.querySelectorAll('.zmesh-fp-rooms')[0] || null))
					|| (nodeGroups[0] && nodeGroups[0].g) || null);
			if (labelAnchor && labelAnchor.parentNode === svg && typeof svg.insertBefore === 'function')
				svg.insertBefore(labelLayer, labelAnchor);
			else
				svg.appendChild(labelLayer);
			var groups = labelLayer.querySelectorAll('.zmesh-fp-label-group');
			Array.prototype.forEach.call(groups, function(g) {
				var rm = null;
				for (var ri = 0; ri < (plan.rooms || []).length; ri++)
					if (plan.rooms[ri].id === g.getAttribute('data-room-id')) { rm = plan.rooms[ri]; break; }
				var chip = (typeof g.querySelector === 'function' ? g.querySelector('.zmesh-fp-label-chip') : (g.querySelectorAll('.zmesh-fp-label-chip')[0] || null));
				if (!rm || !chip)
					return;
				var cw = Number(chip.getAttribute('width')) || 90, ch = Number(chip.getAttribute('height')) || 30;
				var ax0 = Number(g.getAttribute('data-anchor-x')), ay0 = Number(g.getAttribute('data-anchor-y'));
				var ox0 = Number(g.getAttribute('data-origin-x')) || ax0, oy0 = Number(g.getAttribute('data-origin-y')) || ay0;
				var pad = Math.min(16, rm.w * 0.08, rm.h * 0.08);
				var bestX = ax0, bestY = ay0, bestScore = Infinity;
				var N = 5;
				for (var ix = 0; ix <= N; ix++) {
					for (var iy = 0; iy <= N; iy++) {
						var px = rm.x + pad + (rm.w - pad * 2) * (ix / N);
						var py = rm.y + pad + (rm.h - pad * 2) * (iy / N);
						var sp = (isoMode && isoM) ? floorplan.projectPoint(isoM, px, py) : { x: px, y: py };
						var bx = sp.x - cw / 2, by = sp.y - ch / 2, overlap = 0;
						for (var oi = 0; oi < obstacles.length; oi++) {
							var o = obstacles[oi];
							var ox = Math.min(bx + cw, o.x + o.w) - Math.max(bx, o.x);
							var oy = Math.min(by + ch, o.y + o.h) - Math.max(by, o.y);
							if (ox > 0 && oy > 0)
								overlap += ox * oy * (o.weight || 1);
						}
						var score = overlap + Math.hypot(sp.x - ax0, sp.y - ay0) * 5;
						if (score < bestScore) {
							bestScore = score;
							bestX = sp.x; bestY = sp.y;
						}
					}
				}
				g.setAttribute('transform', 'translate(' + (Math.round((bestX - ox0) * 10) / 10) + ' ' + (Math.round((bestY - oy0) * 10) / 10) + ')');
			});
		};
		svg._zmeshPlaceRoomLabels = placeRoomLabels;
	}
	svg._zmeshSetZoom = function(nextZ) {
		var nz = Math.max(0.8, Math.min(2.4, Math.round((Number(nextZ) || 1) * 100) / 100));
		var prevZ = svg._zmeshZoom || 1;
		var wrap = svg.parentNode;
		var relX = 0.5, relY = 0.5;
		if (wrap && wrap.scrollWidth > 0 && wrap.clientWidth > 0) {
			relX = (wrap.scrollLeft + wrap.clientWidth / 2) / wrap.scrollWidth;
			relY = (wrap.scrollTop + wrap.clientHeight / 2) / Math.max(1, wrap.scrollHeight);
		}
		svg._zmeshZoom = nz;
		try { if (window.sessionStorage) window.sessionStorage.setItem('zmesh.fp.zoom.v1', String(nz)); } catch (e) {}
		applyZoomStyle(nz);
		syncIsoPositions();
		if (svg._zmeshPlaceRoomLabels)
			svg._zmeshPlaceRoomLabels();
		if (wrap && nz !== prevZ && wrap.scrollWidth > wrap.clientWidth) {
			wrap.scrollLeft = Math.max(0, Math.round(relX * wrap.scrollWidth - wrap.clientWidth / 2));
			wrap.scrollTop = Math.max(0, Math.round(relY * wrap.scrollHeight - wrap.clientHeight / 2));
		}
		return nz;
	};
	applyZoomStyle(fpZoom);
	syncIsoPositions();
	if (svg._zmeshPlaceRoomLabels)
		svg._zmeshPlaceRoomLabels();
	applyLowPitchLabelAvoidance(svg, isoMode, isoM, plan);
	return svg;
}

function renderMeshTopologySvg(nodes, onSelectNode, opts) {
	opts = opts || {};
	var list = Array.isArray(nodes) ? nodes : [];
	var style = (opts.style === 'modern' || opts.style === 'classic') ? opts.style : getTopoStyle();
	var modern = (style === 'modern');
	var shadowsEnabled = false;
	if (opts.layout === 'floorplan')
		return renderFloorplanTopologySvg(list, onSelectNode, opts);
	var positions = loadTopoPositions(style);

	if (!list.length) {
		return svgEl('svg', {
			'class': 'zmesh-topo-svg' + (modern ? ' zmesh-topo-modern' : ''),
			'data-style': style,
			'width': '720',
			'height': '180',
			'viewBox': '0 0 720 180',
			'preserveAspectRatio': 'xMidYMid meet',
			'data-natural-w': '720',
			'data-natural-h': '180',
			'style': '--zmesh-topo-w:720px;aspect-ratio:720/180;'
		});
	}

	var NODE_W = modern ? 308 : 268;
	var NODE_H = modern ? 116 : 100;
	var CLI_W = modern ? 232 : 214;
	var CLI_H = modern ? 56 : 46;
	var H_GAP_ROUTER = modern ? 148 : 196;
	var H_GAP_CLI = modern ? 104 : 132;
	var ROW_GAP_ROUTER = modern ? 26 : 22;
	var ROW_GAP_CLI = modern ? 12 : 10;
	var PAD_X = modern ? 34 : 28;
	var PAD_Y = modern ? 30 : 24;
	var MIN_W = modern ? 760 : 660;
	var MIN_H = modern ? 230 : 196;
	var MAX_VISIBLE_CLI = 6;

	var root = list.find(function(n) { return n.role === 'controller' || n.role === 'master'; }) || list[0];
	var byId = {};
	list.forEach(function(n, idx) {
		byId[n.node_id] = n;
		if (!n.__topoNodeKey)
			n.__topoNodeKey = 'n:' + String(n.node_id || n.al_mac || n.br_mac || n.hostname || ('idx' + idx));
	});

	var childrenMap = {};
	list.forEach(function(n) { childrenMap[n.node_id] = []; });
	var attached = {};
	attached[root.node_id] = true;

	list.forEach(function(n) {
		if (n.node_id === root.node_id)
			return;
		var pid = n.parent_node_id;
		var p = (pid && byId[pid] && pid !== n.node_id) ? byId[pid] : root;
		childrenMap[p.node_id].push(n);
		attached[n.node_id] = true;
	});

	function buildTree(node, depth, seen) {
		seen[node.node_id] = true;
		var nodeKey = node.__topoNodeKey || ('n:' + String(node.node_id || node.al_mac || ''));
		var item = {
			kind: 'router',
			node: node,
			key: nodeKey,
			depth: depth,
			w: NODE_W,
			h: NODE_H,
			children: [],
			adjEdges: []
		};
		(childrenMap[node.node_id] || []).forEach(function(ch) {
			if (!seen[ch.node_id])
				item.children.push(buildTree(ch, depth + 1, seen));
		});
		var clis = Array.isArray(node.clients) ? node.clients : [];
		if (clis.length > 0 && (node.online !== false || node.node_id === root.node_id)) {
			var showList = (clis.length > MAX_VISIBLE_CLI) ? clis.slice(0, MAX_VISIBLE_CLI - 1) : clis;
			showList.forEach(function(c, ci) {
				item.children.push({
					kind: 'client',
					client: c,
					parentNode: node,
					key: 'c:' + nodeKey + ':' + String(c.mac || c.ip || c.hostname || ('idx' + ci)),
					depth: depth + 1,
					w: CLI_W,
					h: CLI_H,
					children: [],
					adjEdges: []
				});
			});
			if (clis.length > MAX_VISIBLE_CLI) {
				item.children.push({
					kind: 'client_more',
					moreCount: clis.length - (MAX_VISIBLE_CLI - 1),
					totalCount: clis.length,
					parentNode: node,
					key: 'm:' + nodeKey,
					depth: depth + 1,
					w: CLI_W,
					h: modern ? 42 : 36,
					children: [],
					adjEdges: []
				});
			}
		}
		return item;
	}

	var treeRoot = buildTree(root, 0, {});

	function computeSubtreeH(item) {
		if (!item.children.length) {
			item.subH = item.h;
			return item.subH;
		}
		var sum = 0;
		item.children.forEach(function(ch, idx) {
			var h = computeSubtreeH(ch);
			sum += h;
			if (idx > 0) {
				var prevKind = item.children[idx - 1].kind;
				sum += (prevKind === 'router' || ch.kind === 'router') ? ROW_GAP_ROUTER : ROW_GAP_CLI;
			}
		});
		item.subH = Math.max(item.h, sum);
		return item.subH;
	}

	computeSubtreeH(treeRoot);

	var allItems = [];
	var edges = [];
	var maxRight = 0;

	function placeTree(item, xLeft, yTop, parentItem) {
		item.x = xLeft;
		item.cy = Math.round(yTop + item.subH / 2);
		item.y = Math.round(item.cy - item.h / 2);
		if (item.x + item.w > maxRight)
			maxRight = item.x + item.w;
		allItems.push(item);
		if (parentItem)
			edges.push({ parent: parentItem, child: item });

		if (!item.children.length)
			return;
		var totalChildrenH = 0;
		item.children.forEach(function(ch, idx) {
			totalChildrenH += ch.subH;
			if (idx > 0) {
				var prevKind = item.children[idx - 1].kind;
				totalChildrenH += (prevKind === 'router' || ch.kind === 'router') ? ROW_GAP_ROUTER : ROW_GAP_CLI;
			}
		});
		var curY = yTop + Math.round((item.subH - totalChildrenH) / 2);
		item.children.forEach(function(ch, idx) {
			if (idx > 0) {
				var prevKind = item.children[idx - 1].kind;
				curY += (prevKind === 'router' || ch.kind === 'router') ? ROW_GAP_ROUTER : ROW_GAP_CLI;
			}
			var gapX = (ch.kind === 'router') ? H_GAP_ROUTER : H_GAP_CLI;
			placeTree(ch, item.x + item.w + gapX, curY, item);
			curY += ch.subH;
		});
	}

	placeTree(treeRoot, PAD_X, PAD_Y, null);

	var width = Math.max(MIN_W, maxRight + PAD_X);
	var height = Math.max(MIN_H, treeRoot.subH + PAD_Y * 2);

	/* Apply saved drag offsets (clamped inside our viewport so a node can
	 * never be dragged outside the visible SVG). */
	allItems.forEach(function(item) {
		item.baseX = item.x;
		item.baseY = item.y;
		var p = positions[item.key];
		var ox = (p && isFinite(Number(p.x))) ? Number(p.x) : 0;
		var oy = (p && isFinite(Number(p.y))) ? Number(p.y) : 0;
		item.x = Math.round(clampNum(item.baseX + ox, 4, Math.max(4, width - item.w - 4)));
		item.y = Math.round(clampNum(item.baseY + oy, 4, Math.max(4, height - item.h - 4)));
		item.cy = Math.round(item.y + item.h / 2);
	});

	var svg = svgEl('svg', {
		'class': 'zmesh-topo-svg' + (modern ? ' zmesh-topo-modern' : ''),
		'data-style': style,
		'width': String(width),
		'height': String(height),
		'viewBox': '0 0 ' + width + ' ' + height,
		'preserveAspectRatio': 'xMidYMid meet',
		'data-natural-w': String(width),
		'data-natural-h': String(height),
		'style': '--zmesh-topo-w:' + width + 'px;aspect-ratio:' + width + '/' + height + ';'
	});

	shadowsEnabled = modern && allItems.length <= SHADOW_NODE_LIMIT;
	if (shadowsEnabled) {
		var defs = svgEl('defs', {});
		var filter = svgEl('filter', {
			'id': 'zmeshTopoShadow',
			'x': '-20%', 'y': '-20%', 'width': '140%', 'height': '160%',
			'color-interpolation-filters': 'sRGB'
		});
		filter.appendChild(svgEl('feDropShadow', {
			'dx': '0', 'dy': '4', 'stdDeviation': '6',
			'flood-color': '#0f172a', 'flood-opacity': '0.11'
		}));
		defs.appendChild(filter);
		svg.appendChild(defs);
	}

	function edgePathD(x1, y1, x2, y2) {
		var mx = Math.round((x1 + x2) / 2);
		return 'M ' + x1 + ' ' + y1 + ' C ' + mx + ' ' + y1 + ', ' + mx + ' ' + y2 + ', ' + x2 + ' ' + y2;
	}

	/* ---- Edges ------------------------------------------------------- */
	var edgeViews = [];
	edges.forEach(function(edge) {
		var p = edge.parent, c = edge.child;
		var pItem = p, cItem = c;
		pItem.adjEdges.push(edge);
		cItem.adjEdges.push(edge);

		if (c.kind === 'router') {
			var n = c.node;
			var isOnline = (n.online !== false) && !n.blocked;
			var st = backhaulStyle(n, isOnline);
			var linkMeta = st.label;
			if (isOnline && !n.need_re_pair) {
				var spd = (n.backhaul_type === 'wired') ?
					formatSpeedShort(n.link_tx_mbps || n.link_rx_mbps) :
					formatWifiSpeedShort(n.link_tx_mbps || n.link_rx_mbps);
				if (n.backhaul_type === 'wired') {
					if (n.link_port_shared && !spd) {
						linkMeta = n.backhaul_port ? ((_('via') + ' ') + n.backhaul_port + (' ' + _('Wired'))) : _('Wired Backhaul');
					} else {
						linkMeta = (n.backhaul_port ? (n.backhaul_port + (' ' + _('Wired'))) : _('Wired Backhaul')) + (spd ? (' · ' + spd) : '');
					}
				} else if (n.backhaul_type === 'fttr') {
					linkMeta = st.label;
				} else {
					linkMeta = st.label + (spd ? (' · ' + spd) : '');
					if (n.link_rssi_dbm !== null && n.link_rssi_dbm !== undefined && isFinite(Number(n.link_rssi_dbm)))
						linkMeta += ' ' + Number(n.link_rssi_dbm).toFixed(0) + 'dBm';
				}
			}

			var glowEl = null;
			if (modern) {
				glowEl = svgEl('path', {
					'class': 'zmesh-tedge-glow',
					'fill': 'none',
					'stroke': isOnline ? 'var(--zmesh-accent)' : 'var(--zmesh-muted)',
					'stroke-width': 7,
					'stroke-opacity': isOnline ? 0.13 : 0.08,
					'stroke-linecap': 'round'
				});
				svg.appendChild(glowEl);
			}
			var pathEl = svgEl('path', {
				'class': 'zmesh-tedge-main',
				'd': 'M 0 0',
				'fill': 'none',
				'stroke': st.color,
				'stroke-width': modern ? (isOnline ? 2.6 : 2) : 2.2,
				'stroke-linecap': modern ? 'round' : null,
				'stroke-dasharray': st.dash
			});
			svg.appendChild(pathEl);
			var flowEl = null;
			if (modern && isOnline) {
				flowEl = svgEl('path', {
					'class': 'zmesh-tedge-flow',
					'd': 'M 0 0',
					'fill': 'none',
					'stroke': st.color,
					'stroke-width': 1.8,
					'stroke-linecap': 'round'
				});
				svg.appendChild(flowEl);
			}

			var pillW = Math.min(modern ? 190 : 220, Math.max(78, approxTextPx(linkMeta, modern ? 10.5 : 11) + (modern ? 22 : 20)));
			var pillRect = svgEl('rect', {
				'x': 0, 'y': 0,
				'width': Math.round(pillW),
				'height': modern ? 21 : 22,
				'rx': modern ? 10.5 : 11,
				'fill': 'var(--zmesh-surface)',
				'stroke': st.color,
				'stroke-opacity': isOnline ? (modern ? '0.35' : '0.45') : '0.3',
				'stroke-width': 1.2,
				'filter': shadowsEnabled ? 'url(#zmeshTopoShadow)' : null
			});
			var pillText = svgEl('text', {
				'x': 0, 'y': 0,
				'text-anchor': 'middle',
				'fill': isOnline ? (modern ? 'var(--zmesh-accent)' : 'var(--zmesh-text)') : 'var(--zmesh-muted)',
				'font-size': modern ? 10.5 : 11,
				'font-weight': modern ? 700 : 600,
				'pointer-events': 'none'
			}, [ linkMeta ]);
			svg.appendChild(pillRect);
			svg.appendChild(pillText);

			var er = {
				parent: p, child: c, isRouter: true,
				glowEl: glowEl, pathEl: pathEl, flowEl: flowEl, pillRect: pillRect, pillText: pillText,
				pillW: Math.round(pillW), pillH: modern ? 21 : 22
			};
			er.layout = function() {
				var x1 = p.x + p.w, y1 = p.cy, x2 = c.x, y2 = c.cy;
				var d = edgePathD(x1, y1, x2, y2);
				if (er.glowEl)
					er.glowEl.setAttribute('d', d);
				if (er.flowEl)
					er.flowEl.setAttribute('d', d);
				er.pathEl.setAttribute('d', d);
				var mx = Math.round((x1 + x2) / 2), my = Math.round((y1 + y2) / 2);
				er.pillRect.setAttribute('x', String(Math.round(mx - er.pillW / 2)));
				er.pillRect.setAttribute('y', String(my - Math.round(er.pillH / 2)));
				er.pillText.setAttribute('x', String(mx));
				er.pillText.setAttribute('y', String(my + (modern ? 3.6 : 3.8)));
			};
			edge.layout = er.layout;
			edgeViews.push(er);
		} else {
			var isWiredCli = (c.kind === 'client' && c.client.conn_type === 'wired');
			var isLanCli = (c.kind === 'client' && c.client.conn_type === 'lan');
			var cliColor = isWiredCli ? 'var(--zmesh-ok)' : (isLanCli ? 'var(--zmesh-muted)' : 'var(--zmesh-accent)');
			var cliGlow = null;
			if (modern && c.kind === 'client') {
				cliGlow = svgEl('path', {
					'class': 'zmesh-tedge-glow',
					'fill': 'none',
					'stroke': cliColor,
					'stroke-width': 5,
					'stroke-opacity': 0.09,
					'stroke-linecap': 'round'
				});
				svg.appendChild(cliGlow);
			}
			var cliPath = svgEl('path', {
				'class': 'zmesh-tedge-cli',
				'd': 'M 0 0',
				'fill': 'none',
				'stroke': cliColor,
				'stroke-opacity': modern ? (isLanCli ? '0.5' : '0.65') : (isLanCli ? '0.45' : '0.55'),
				'stroke-width': modern ? 1.8 : 1.5,
				'stroke-linecap': modern ? 'round' : null,
				'stroke-dasharray': (isWiredCli || isLanCli) ? null : (modern ? '5,4' : '4,3')
			});
			svg.appendChild(cliPath);

			var cliRect = null, cliText = null, cliW = 0;
			if (c.kind === 'client') {
				var cliSpd = isWiredCli ?
					formatSpeedShort(c.client.port_speed_mbps || c.client.tx_mbps || c.client.rx_mbps) :
					formatWifiSpeedShort(c.client.tx_mbps || c.client.rx_mbps);
				var genTag = (c.client.wifi_gen >= 4 && c.client.wifi_gen <= 7) ? ('W' + c.client.wifi_gen) : '';
				var bandTag = c.client.band ? (c.client.band + (genTag ? ('/' + genTag) : '')) : 'Wi-Fi';
				var cliLbl = isWiredCli ?
					((c.client.port_label || c.client.ifname || _('Wired')) + (cliSpd ? (' · ' + cliSpd) : '')) :
					(isLanCli ?
						(c.client.ifname ? ((_('via') + ' ') + c.client.ifname) : _('LAN')) :
						(bandTag + (c.client.signal !== null && c.client.signal !== undefined ? (' ' + c.client.signal + 'dBm') : (cliSpd ? (' · ' + cliSpd) : ''))));
				cliW = Math.min(180, Math.max(54, approxTextPx(cliLbl, 10) + 14));
				cliRect = svgEl('rect', {
					'x': 0, 'y': 0,
					'width': Math.round(cliW),
					'height': modern ? 19 : 18,
					'rx': modern ? 9.5 : 9,
					'fill': 'var(--zmesh-surface)',
					'stroke': 'var(--zmesh-border-strong)',
					'stroke-width': 1,
					'stroke-opacity': modern ? '0.7' : '1',
					'filter': shadowsEnabled ? 'url(#zmeshTopoShadow)' : null
				});
				cliText = svgEl('text', {
					'x': 0, 'y': 0,
					'text-anchor': 'middle',
					'fill': modern ? cliColor : 'var(--zmesh-muted)',
					'font-size': 10,
					'font-weight': modern ? 600 : 500,
					'pointer-events': 'none'
				}, [ cliLbl ]);
				svg.appendChild(cliRect);
				svg.appendChild(cliText);
			}

			var ec = {
				parent: p, child: c, isRouter: false,
				glowEl: cliGlow, pathEl: cliPath, pillRect: cliRect, pillText: cliText,
				pillW: Math.round(cliW), pillH: modern ? 19 : 18
			};
			ec.layout = function() {
				var x1 = p.x + p.w, y1 = p.cy, x2 = c.x, y2 = c.cy;
				var d = edgePathD(x1, y1, x2, y2);
				if (ec.glowEl)
					ec.glowEl.setAttribute('d', d);
				ec.pathEl.setAttribute('d', d);
				if (ec.pillRect && ec.pillText) {
					var mx = Math.round((x1 + x2) / 2), my = Math.round((y1 + y2) / 2);
					ec.pillRect.setAttribute('x', String(Math.round(mx - ec.pillW / 2)));
					ec.pillRect.setAttribute('y', String(my - Math.round(ec.pillH / 2)));
					ec.pillText.setAttribute('x', String(mx));
					ec.pillText.setAttribute('y', String(my + 3.2));
				}
			};
			edge.layout = ec.layout;
			edgeViews.push(ec);
		}
	});

	var pendingIcons = [];
	var nodeGroups = [];

	function attachNodeInteractions(g, item, clickHandler) {
		g.addEventListener('click', function(ev) {
			if (item.justDragged) {
				item.justDragged = false;
				ev.preventDefault();
				return;
			}
			if (typeof clickHandler === 'function')
				clickHandler(ev);
		});
		if (typeof window === 'undefined' || typeof window.addEventListener !== 'function')
			return;

		g.style.cursor = 'grab';
		g.style.touchAction = 'none';
		g.addEventListener('pointerdown', function(ev) {
			if (activeTopoDrag || (ev.button !== undefined && ev.button !== 0))
				return;
			if (ev.target && ev.target.closest) {
				var tag = (ev.target.closest('a') || {}).tagName;
				if (tag === 'A')
					return;
			}
			var ctm = svg.getScreenCTM();
			if (!ctm)
				return;
			var startClientX = ev.clientX, startClientY = ev.clientY;
			var pt = svg.createSVGPoint();
			pt.x = ev.clientX; pt.y = ev.clientY;
			var invCtm = (typeof ctm.inverse === 'function') ? ctm.inverse() : null;
			var start = invCtm ? pt.matrixTransform(invCtm) : { x: ev.clientX, y: ev.clientY };
			var startX = item.x, startY = item.y;
			var moved = false, finished = false;
			var rafId = null, pendingMove = false, lastClientX = 0, lastClientY = 0;
			activeTopoDrag = { key: item.key, item: item };
			if (ev.pointerId != null) {
				try { if (typeof g.setPointerCapture === 'function') g.setPointerCapture(ev.pointerId); } catch (e) {}
			}

			function toSvg(clientX, clientY) {
				var p2 = svg.createSVGPoint();
				p2.x = clientX; p2.y = clientY;
				return invCtm ? p2.matrixTransform(invCtm) : { x: clientX, y: clientY };
			}
			function applyMove(clientX, clientY) {
				var dxPx = clientX - startClientX;
				var dyPx = clientY - startClientY;
				if (!moved && (Math.abs(dxPx) + Math.abs(dyPx)) < 4)
					return;
				moved = true;
				item.justDragged = true;
				g.classList.add('is-dragging');
				var cur = toSvg(clientX, clientY);
				var nx = startX + (cur.x - start.x);
				var ny = startY + (cur.y - start.y);
				placeNode(Math.round(clampNum(nx, 4, Math.max(4, width - item.w - 4))),
					Math.round(clampNum(ny, 4, Math.max(4, height - item.h - 4))));
			}
			function placeNode(x, y) {
				item.x = x;
				item.y = y;
				item.cy = Math.round(item.y + item.h / 2);
				g.setAttribute('transform', 'translate(' + item.x + ',' + item.y + ')');
				item.adjEdges.forEach(function(e2) { if (e2.layout) e2.layout(); });
			}
			function flushDrag() {
				rafId = null;
				if (finished || !pendingMove)
					return;
				pendingMove = false;
				applyMove(lastClientX, lastClientY);
			}
			function onMove(ev2) {
				if (!sameDragPointer(ev, ev2))
					return;
				lastClientX = ev2.clientX;
				lastClientY = ev2.clientY;
				pendingMove = true;
				if (rafId === null)
					rafId = scheduleFrame(flushDrag);
				if (ev2.cancelable)
					ev2.preventDefault();
			}
			function onEnd(ev2) {
				if (finished || (ev2.type !== 'blur' && !sameDragPointer(ev, ev2)))
					return;
				if (ev2.type === 'lostpointercapture' && ev2.target !== g)
					return;
				finished = true;
				cancelFrame(rafId);
				rafId = null;
				window.removeEventListener('pointermove', onMove);
				window.removeEventListener('pointerup', onEnd);
				window.removeEventListener('pointercancel', onEnd);
				window.removeEventListener('blur', onEnd);
				g.removeEventListener('lostpointercapture', onEnd);
				if (ev && typeof g.releasePointerCapture === 'function' && ev.pointerId != null) {
					try { g.releasePointerCapture(ev.pointerId); } catch (e) {}
				}
				if (ev2.type === 'pointerup' && pendingMove)
					applyMove(lastClientX, lastClientY);
				pendingMove = false;
				g.classList.remove('is-dragging');
				if (activeTopoDrag && activeTopoDrag.key === item.key)
					activeTopoDrag = null;
				if (ev2.type === 'pointerup' && moved) {
					positions[item.key] = {
						x: Math.round(item.x - item.baseX),
						y: Math.round(item.y - item.baseY)
					};
					saveTopoPositions(style, positions);
					window.setTimeout(function() { item.justDragged = false; }, 120);
				} else if (moved) {
					placeNode(startX, startY);
					item.justDragged = false;
				}
			}
			window.addEventListener('pointermove', onMove, { passive: false });
			window.addEventListener('pointerup', onEnd);
			window.addEventListener('pointercancel', onEnd);
			window.addEventListener('blur', onEnd);
			g.addEventListener('lostpointercapture', onEnd);
			if (ev.cancelable)
				ev.preventDefault();
		});
		g.addEventListener('dragstart', function(ev) { ev.preventDefault(); });
	}

	edgeViews.forEach(function(e) { e.layout(); });

	allItems.forEach(function(item) {
		var g;
		if (item.kind === 'router') {
			var n = item.node;
			var isRoot = n.node_id === root.node_id;
			var isOnline = isRoot || ((n.online !== false) && !n.blocked);
			var stroke = isRoot ? 'var(--zmesh-accent)' : backhaulStyle(n, isOnline).color;
			var cliList = Array.isArray(n.clients) ? n.clients : [];
			var wifiCnt = cliList.filter(function(c) { return c.conn_type !== 'wired' && c.conn_type !== 'lan'; }).length;
			var lanCnt = cliList.filter(function(c) { return c.conn_type === 'lan'; }).length;
			var wiredCnt = cliList.length - wifiCnt - lanCnt;
			var titleTag = isRoot ? (n.role === 'master' ? _('[AC Controller]') : (n.role === 'agent' ? '[' + _('Agent') + ']' : _('[Controller]'))) : (isOnline ? '' : _('[Offline]'));
			var titlePrefix = titleTag ? (titleTag + ' ') : '';
			var titleStr = truncPx(titlePrefix + (n.alias || n.hostname || n.node_id), modern ? 168 : 182, 13);
			var oemRealName = (n.proto && isOemStockProto(n.proto)) ?
				(protoTag(n) + (n.oem_name && n.oem_name !== protoTag(n) ? (' · ' + n.oem_name) : '')) :
				(n.oem_name || n.model || protoTag(n));
			var oemStr = truncPx(oemRealName, modern ? 186 : 198, 10.8);
			var ipStr = n.ip || '-';
			var bottomText = _('Waiting for node to reconnect...');
			var bottomFill = isOnline ? 'var(--zmesh-accent)' : 'var(--zmesh-muted)';

			if (n.need_re_pair) {
				bottomText = (n.tx_status === 'auth_failed')
					? _('ubus auth failed · Verify router admin password')
					: _('Main Wi-Fi passphrase changed · Press Mesh button to resync');
				bottomFill = 'var(--zmesh-warn)';
			} else if (isOnline) {
				if (n.role === 'master') {
					bottomText = cliList.length ? _('Standalone AC · LAN clients: %d').format(cliList.length) : _('Standalone AC Mode (local Wi-Fi independent)');
				} else if (wifiCnt > 0 && (wiredCnt + lanCnt) > 0) {
					bottomText = (lanCnt > 0 ? _('Wireless %d · LAN %d') : _('Wireless %d · Wired %d')).format(wifiCnt, wiredCnt + lanCnt);
				} else {
					bottomText = _('Associated clients: %d').format(cliList.length);
				}
			}

			var dotFill = n.blocked ? 'var(--zmesh-err)' : (isOnline ? 'var(--zmesh-ok)' : 'var(--zmesh-muted)');
			var dotTip = n.blocked ? _('Node Isolated') : (isOnline ? _('Online') : _('Offline'));

			var iconImg, children;
			if (modern) {
				iconImg = svgEl('image', {
					'x': 25, 'y': 42,
					'width': 30, 'height': 30,
					'preserveAspectRatio': 'xMidYMid meet'
				});
				children = [
					svgEl('rect', {
						'x': 0, 'y': 0,
						'width': item.w, 'height': item.h,
						'rx': 18,
						'fill': isOnline ? 'var(--zmesh-surface)' : 'var(--zmesh-surface-alt)',
						'stroke': stroke,
						'stroke-width': isRoot ? 2.4 : 1.5,
						'stroke-dasharray': isOnline ? null : '6,4',
						'filter': shadowsEnabled ? 'url(#zmeshTopoShadow)' : null
					}),
					svgEl('rect', {
						'x': 14, 'y': 35,
						'width': 52, 'height': 52,
						'rx': 15,
						'fill': isRoot ? 'var(--zmesh-accent-soft)' : (isOnline ? 'var(--zmesh-accent-soft)' : 'var(--zmesh-surface)'),
						'stroke': isRoot ? 'var(--zmesh-accent)' : 'var(--zmesh-border)',
						'stroke-opacity': isRoot ? '0.35' : '0.8',
						'stroke-width': 1
					}),
					iconImg,
					svgEl('circle', {
						'cx': item.w - 22, 'cy': 22, 'r': 9,
						'fill': n.blocked ? 'var(--zmesh-err-soft)' : (isOnline ? 'var(--zmesh-ok-soft)' : 'var(--zmesh-surface-alt)')
					}),
					isOnline ? svgEl('circle', {
						'class': 'zmesh-status-pulse',
						'cx': item.w - 22, 'cy': 22, 'r': 6.5,
						'fill': dotFill
					}) : null,
					svgEl('circle', {
						'cx': item.w - 22, 'cy': 22, 'r': 4.5,
						'fill': dotFill
					}, [ svgEl('title', {}, [ dotTip ]) ]),
					svgEl('text', {
						'x': 80, 'y': 31,
						'fill': isOnline ? 'var(--zmesh-text)' : 'var(--zmesh-muted)',
						'font-size': 14,
						'font-weight': 800,
						'letter-spacing': '-0.01em'
					}, [ titleStr ]),
					svgEl('text', {
						'x': 80, 'y': 50,
						'fill': 'var(--zmesh-muted)',
						'font-size': 10.8
					}, [ oemStr ]),
					svgEl('text', {
						'x': 80, 'y': 68,
						'fill': isOnline ? 'var(--zmesh-text-sec, var(--zmesh-muted))' : 'var(--zmesh-muted)',
						'font-size': 10.6,
						'font-weight': 600,
						'font-family': 'var(--zmesh-mono)'
					}, [ truncPx(ipStr, 178, 10.6) ]),
					svgEl('text', {
						'x': 80, 'y': 88,
						'fill': bottomFill,
						'font-size': 10.8,
						'font-weight': 700
					}, [ truncPx(bottomText, 186, 10.8) ]),
					svgEl('rect', {
						'x': 0, 'y': item.h - 4,
						'width': item.w, 'height': 4,
						'rx': 2,
						'fill': isRoot ? 'var(--zmesh-accent)' : (isOnline ? stroke : 'transparent'),
						'opacity': isRoot ? 0.9 : 0.45
					})
				];
			} else {
				iconImg = svgEl('image', {
					'x': 17, 'y': item.h / 2 - 13,
					'width': 26, 'height': 26,
					'preserveAspectRatio': 'xMidYMid meet'
				});
				children = [
					svgEl('rect', {
						'x': 0, 'y': 0,
						'width': item.w, 'height': item.h,
						'rx': 12,
						'fill': isOnline ? 'var(--zmesh-surface)' : 'var(--zmesh-surface-alt)',
						'stroke': stroke,
						'stroke-width': isRoot ? 2.4 : 1.9,
						'stroke-dasharray': isOnline ? null : '5,4'
					}),
					svgEl('rect', {
						'x': 11, 'y': item.h / 2 - 19,
						'width': 38, 'height': 38,
						'rx': 9,
						'fill': isOnline ? '#ffffff' : 'var(--zmesh-surface)',
						'stroke': 'var(--zmesh-border)',
						'stroke-width': 1
					}),
					iconImg,
					svgEl('text', {
						'x': 58, 'y': 24,
						'fill': isOnline ? 'var(--zmesh-text)' : 'var(--zmesh-muted)',
						'font-size': 13,
						'font-weight': 700
					}, [ titleStr ]),
					svgEl('text', {
						'x': 58, 'y': 43,
						'fill': 'var(--zmesh-muted)',
						'font-size': 10.8
					}, [ oemStr ]),
					svgEl('text', {
						'x': 58, 'y': 62,
						'fill': 'var(--zmesh-muted)',
						'font-size': 10.8,
						'font-family': 'var(--zmesh-mono)'
					}, [ truncPx(ipStr, 198, 10.8) ]),
					svgEl('text', {
						'x': 58, 'y': 82,
						'fill': bottomFill,
						'font-size': 10.8,
						'font-weight': 600
					}, [ truncPx(bottomText, 198, 10.8) ]),
					svgEl('circle', {
						'cx': item.w - 14, 'cy': 15, 'r': 4.5,
						'fill': dotFill
					}, [ svgEl('title', {}, [ dotTip ]) ])
				];
			}
			var initRouter = resolveRouterInitialIcon(n);
			pendingIcons.push({ el: iconImg, mac: n.al_mac || n.br_mac || '', opts: { isRouter: true }, fallback: initRouter.fallback });
			setSvgImageHref(iconImg, initRouter.src, initRouter.fallback);

			g = svgEl('g', {
				'class': 'zmesh-topo-node zmesh-topo-node-router' + (isRoot ? ' is-root' : '') + (isOnline ? '' : ' is-offline'),
				'transform': 'translate(' + item.x + ',' + item.y + ')',
				'data-node-key': item.key
			}, children);
			attachNodeInteractions(g, item, typeof onSelectNode === 'function' ? function() { onSelectNode(n); } : null);
			svg.appendChild(g);
			nodeGroups.push({ item: item, g: g });
		} else if (item.kind === 'client') {
			var cli = item.client;
			var pNode = item.parentNode;
			var dispCli = cli.alias || cli.hostname || cli.ip || cli.mac || _('Client Device');
			var cName = truncStr(dispCli, modern ? 19 : 18);
			var cSub = truncStr((cli.ip && (cli.alias || cli.hostname) ? cli.ip : (cli.mac || '')).toUpperCase(), modern ? 24 : 21);

			var cliImg, cKids;
			if (modern) {
				cliImg = svgEl('image', {
					'x': 21, 'y': item.h / 2 - 10,
					'width': 20, 'height': 20,
					'preserveAspectRatio': 'xMidYMid meet'
				});
				cKids = [
					svgEl('rect', {
						'x': 0, 'y': 0,
						'width': item.w, 'height': item.h,
						'rx': 14,
						'fill': 'var(--zmesh-surface)',
						'stroke': 'var(--zmesh-border-soft, var(--zmesh-border))',
						'stroke-width': 1.2,
						'filter': shadowsEnabled ? 'url(#zmeshTopoShadow)' : null
					}),
					svgEl('rect', {
						'x': 10, 'y': item.h / 2 - 15,
						'width': 30, 'height': 30,
						'rx': 10,
						'fill': 'var(--zmesh-accent-soft)',
						'stroke': 'var(--zmesh-border)',
						'stroke-opacity': '0.6',
						'stroke-width': 1
					}),
					cliImg,
					svgEl('text', {
						'x': 50, 'y': item.h / 2 - 4,
						'fill': 'var(--zmesh-text)',
						'font-size': 12,
						'font-weight': 700
					}, [ cName ]),
					svgEl('text', {
						'x': 50, 'y': item.h / 2 + 12,
						'fill': 'var(--zmesh-muted)',
						'font-size': 10,
						'font-family': 'var(--zmesh-mono)'
					}, [ cSub ])
				];
			} else {
				cliImg = svgEl('image', {
					'x': 11, 'y': item.h / 2 - 10,
					'width': 20, 'height': 20,
					'preserveAspectRatio': 'xMidYMid meet'
				});
				cKids = [
					svgEl('rect', {
						'x': 0, 'y': 0,
						'width': item.w, 'height': item.h,
						'rx': 9,
						'fill': 'var(--zmesh-surface)',
						'stroke': 'var(--zmesh-border-strong)',
						'stroke-width': 1.2
					}),
					svgEl('rect', {
						'x': 7, 'y': item.h / 2 - 14,
						'width': 28, 'height': 28,
						'rx': 7,
						'fill': '#ffffff',
						'stroke': 'var(--zmesh-border)',
						'stroke-width': 1
					}),
					cliImg,
					svgEl('text', {
						'x': 42, 'y': 19,
						'fill': 'var(--zmesh-text)',
						'font-size': 11.5,
						'font-weight': 600
					}, [ cName ]),
					svgEl('text', {
						'x': 42, 'y': 35,
						'fill': 'var(--zmesh-muted)',
						'font-size': 10,
						'font-family': 'var(--zmesh-mono)'
					}, [ cSub ])
				];
			}
			setSvgImageHref(cliImg, ouiIconUrl('computer.svg'), FALLBACK_CLIENT_SVG);
			pendingIcons.push({ el: cliImg, mac: cli.mac || '', opts: { isRouter: false }, fallback: FALLBACK_CLIENT_SVG });

			g = svgEl('g', {
				'class': 'zmesh-topo-node zmesh-topo-node-client',
				'transform': 'translate(' + item.x + ',' + item.y + ')',
				'data-node-key': item.key
			}, cKids);
			attachNodeInteractions(g, item, typeof onSelectNode === 'function' ? function() { onSelectNode(pNode); } : null);
			svg.appendChild(g);
			nodeGroups.push({ item: item, g: g });
		} else if (item.kind === 'client_more') {
			var mpNode = item.parentNode;
			var moreKids;
			if (modern) {
				moreKids = [
					svgEl('rect', {
						'x': 0, 'y': 0,
						'width': item.w, 'height': item.h,
						'rx': 14,
						'fill': 'var(--zmesh-accent-soft)',
						'stroke': 'var(--zmesh-accent)',
						'stroke-opacity': '0.35',
						'stroke-width': 1.2,
						'stroke-dasharray': '5,4'
					}),
					svgEl('text', {
						'x': Math.round(item.w / 2), 'y': item.h / 2 + 4,
						'text-anchor': 'middle',
						'fill': 'var(--zmesh-accent)',
						'font-size': 11.5,
						'font-weight': 700
					}, [ _('+%d more clients (click to view all)').format(item.moreCount) ])
				];
			} else {
				moreKids = [
					svgEl('rect', {
						'x': 0, 'y': 0,
						'width': item.w, 'height': item.h,
						'rx': 9,
						'fill': 'var(--zmesh-accent-soft)',
						'stroke': 'var(--zmesh-accent)',
						'stroke-opacity': '0.4',
						'stroke-width': 1.2,
						'stroke-dasharray': '4,3'
					}),
					svgEl('text', {
						'x': Math.round(item.w / 2), 'y': item.h / 2 + 4,
						'text-anchor': 'middle',
						'fill': 'var(--zmesh-accent)',
						'font-size': 11.5,
						'font-weight': 600
					}, [ _('+%d more clients (click to view all)').format(item.moreCount) ])
				];
			}
			g = svgEl('g', {
				'class': 'zmesh-topo-node zmesh-topo-node-more',
				'transform': 'translate(' + item.x + ',' + item.y + ')',
				'data-node-key': item.key
			}, moreKids);
			attachNodeInteractions(g, item, typeof onSelectNode === 'function' ? function() { onSelectNode(mpNode); } : null);
			svg.appendChild(g);
			nodeGroups.push({ item: item, g: g });
		}
	});

	if (typeof window !== 'undefined' && typeof document !== 'undefined') {
		nodeGroups.forEach(function(entry) {
			var item = entry.item, g = entry.g;
			function applyFocus(on) {
				svg.classList.toggle('has-focus', on);
				if (!on) {
					nodeGroups.forEach(function(e) { e.g.classList.remove('is-focus', 'is-dimmed'); });
					edgeViews.forEach(function(ev) {
						[ ev.pathEl, ev.glowEl, ev.flowEl, ev.pillRect, ev.pillText ].forEach(function(el) {
							if (el)
								el.classList.remove('is-focus', 'is-dimmed');
						});
					});
					return;
				}
				var related = {};
				related[item.key] = true;
				edges.forEach(function(edge) {
					if (edge.parent === item || edge.child === item) {
						related[edge.parent.key] = true;
						related[edge.child.key] = true;
					}
				});
				nodeGroups.forEach(function(e) {
					e.g.classList.toggle('is-focus', e.item === item);
					e.g.classList.toggle('is-dimmed', !related[e.item.key]);
				});
				edgeViews.forEach(function(ev) {
					var onEdge = (ev.parent === item || ev.child === item);
					[ ev.pathEl, ev.glowEl, ev.flowEl, ev.pillRect, ev.pillText ].forEach(function(el) {
						if (!el)
							return;
						el.classList.toggle('is-focus', onEdge);
						el.classList.toggle('is-dimmed', !onEdge);
					});
				});
			}
			g.addEventListener('pointerenter', function() { if (!activeTopoDrag) applyFocus(true); });
			g.addEventListener('pointerleave', function() { if (!activeTopoDrag) applyFocus(false); });
		});
	}

	if (pendingIcons.length) {
		ensureOUI().then(function(oui) {
			if (!oui)
				return;
			pendingIcons.forEach(function(entry) {
				resolveSvgViaOUI(oui, entry);
			});
		});
	}

	return svg;
}

function renderPortStrip(ports) {
	var list = Array.isArray(ports) ? ports : [];
	if (!list.length)
		return '';
	return E('div', { 'class': 'zmesh-port-strip' }, list.map(function(p) {
		var isUp = !!p.up;
		var spdTxt = isUp ? (formatSpeedShort(p.speed_mbps) || (p.max_speed_mbps ? formatSpeedShort(p.max_speed_mbps) : _('Linked'))) : _('No Link');
		var roleTxt = (p.role === 'wan') ? 'WAN' : ((p.role === 'uplink') ? _('Uplink') : '');
		var titleTip = (p.label || p.ifname || _('Port')) +
			(roleTxt ? (' (' + roleTxt + ')') : '') + ' · ' +
			(isUp ? ((_('Link rate') + ' ') + (p.speed_mbps || p.max_speed_mbps || 1000) + ' Mbps' + (p.duplex && p.duplex !== 'unknown' ? (' / ' + p.duplex) : '')) : _('Unplugged')) +
			(p.max_speed_mbps ? ((' ' + _('· PHY max') + ' ') + formatSpeedShort(p.max_speed_mbps)) : '');
		return E('span', {
			'class': 'zmesh-port-chip ' + (isUp ? 'zmesh-port-chip-up' : 'zmesh-port-chip-down'),
			'title': titleTip
		}, [
			E('span', { 'class': 'zmesh-port-dot' }),
			E('strong', {}, [ String(p.label || p.ifname || ('LAN' + (p.slot || ''))) ]),
			roleTxt ? E('span', { 'class': 'zmesh-port-role' }, [ String(roleTxt) ]) : '',
			E('span', {}, [ String(spdTxt) ])
		]);
	}));
}

function renderClientBandPills(c) {
	var out = [];
	if (!c)
		return out;
	if (c.conn_type === 'wired') {
		var pLbl = c.port_label || c.ifname || 'LAN';
		var spd = formatSpeedShort(c.port_speed_mbps || c.tx_mbps || c.rx_mbps);
		out.push(pill('ok', (_('Wired ·') + ' ') + pLbl + (spd ? (' ' + spd) : '')));
	} else if (c.conn_type === 'lan') {
		out.push(pill('muted', (_('LAN · via') + ' ') + (c.ifname || 'br-lan')));
	} else {
		var b = c.band || '';
		var tone = (b === 'MLO' || b === '6G') ? 'purple' : ((b === '2.4G') ? 'cyan' : (b ? 'accent' : 'muted'));
		var gen = (c.wifi_gen >= 4 && c.wifi_gen <= 7) ? (' · Wi-Fi ' + c.wifi_gen) : '';
		out.push(pill(tone, (b || 'Wi-Fi') + gen));
		if (c.vap_role === 'guest')
			out.push(pill('warn', _('Guest')));
		else if (c.vap_role === 'iot')
			out.push(pill('cyan', 'IoT'));
		var kvr = [];
		if (c.kv_11k) kvr.push('k');
		if (c.kv_11v) kvr.push('v');
		if (c.kv_11r) kvr.push('r');
		if (kvr.length)
			out.push(pill('muted', '11' + kvr.join('/')));
	}
	if (c.pinned_node)
		out.push(pill('cyan', _('Pin Node:') + (c.pinned_node_name || c.pinned_node)));
	if (c.pinned_band === '2g' || c.pinned_band === '5g' || c.pinned_band === '6g')
		out.push(pill('purple', c.pinned_band === '2g' ? _('Pin 2.4G') : (c.pinned_band === '6g' ? _('Pin 6G') : _('Pin 5G'))));
	/* Listed under a node's Wi-Fi, so it got in all the same */
	if (c.blocked)
		out.push((c.conn_type === 'wired' || c.conn_type === 'lan') ? pill('err', _('Wi-Fi blocked')) :
			pill('warn', _('Wi-Fi blocked, but still connected')));
	return out;
}

/* Names of the online nodes that do not enforce the MAC list */
function noBlockNodes(nodes) {
	return (Array.isArray(nodes) ? nodes : []).filter(function(n) {
		return n.online !== false && n.capabilities && n.capabilities.block === false;
	}).map(function(n) {
		return n.alias || n.hostname || n.node_id;
	});
}

function openClientActionModal(client, currentNode, allNodes, onDone, onCancel) {
	var c = client || {};
	var curNode = currentNode || {};
	var nodes = Array.isArray(allNodes) ? allNodes : [];
	var isWifi = (c.conn_type !== 'wired' && c.conn_type !== 'lan');
	var canSteer = isWifi && !(curNode.capabilities && curNode.capabilities.steer === false);
	var canKick = isWifi && !(curNode.capabilities && curNode.capabilities.kick === false);
	var noBlock = isWifi ? noBlockNodes(nodes) : [];
	var initTarget = '';
	var steerCandidates = nodes.filter(function(n) {
		return n.role !== 'master' && n.online !== false &&
		       n.proto !== 'ext-ap' && n.node_id !== curNode.node_id &&
		       Array.isArray(n.radios) && n.radios.length > 0;
	});
	if (steerCandidates.length > 0)
		initTarget = steerCandidates[0].node_id;

	var pinCandidates = nodes.filter(function(n) {
		return n.role !== 'master' &&
		       n.proto !== 'ext-ap' &&
		       Array.isArray(n.radios) && n.radios.length > 0;
	});
	var data = {
		client: {
			alias: c.alias || '',
			target_node: initTarget,
			pinned_node: c.pinned_node || '',
			pinned_band: c.pinned_band || ''
		}
	};
	var m = new form.JSONMap(data, null);
	var s = m.section(form.NamedSection, 'client', 'client');
	var o;

	o = s.option(form.Value, 'alias', _('Client Alias'));
	o.placeholder = c.hostname || c.ip || c.mac || _('e.g. Living Room TV / My Phone (leave empty to restore hostname)');
	o.rmempty = true;

	if (isWifi && pinCandidates.length > 0) {
		o = s.option(form.ListValue, 'pinned_node', _('Bind Access Point (Pin Node)'));
		o.value('', _('Unbound (Allow free roaming)'));
		pinCandidates.forEach(function(pn) {
			o.value(pn.node_id, (pn.alias || pn.hostname || pn.node_id) + ' (' + protoTag(pn) + ')');
		});
		o = s.option(form.ListValue, 'pinned_band', _('Band Preference'));
		o.value('', _('Auto Select'));
		o.value('6g', _('Prefer / Pin 6G'));
		o.value('5g', _('Prefer / Pin 5G'));
		o.value('2g', _('Prefer / Pin 2.4G'));
	}

	if (canSteer && steerCandidates.length > 0) {
		o = s.option(form.ListValue, 'target_node', _('802.11v Roaming Steering Target'));
		steerCandidates.forEach(function(tn) {
			o.value(tn.node_id, (tn.alias || tn.hostname || tn.node_id) + ' (' + protoTag(tn) + ')');
		});
	}

	var errEl = E('div', { 'class': 'alert-message danger', 'style': 'display:none;margin-bottom:10px;' });

	function execClientRpc(payload, okMsg) {
		errEl.style.display = 'none';
		return callClientAction(payload).then(function(res) {
			if (res && res.ok === false) {
				errEl.textContent = res.error || _('Operation execution failed');
				errEl.style.display = '';
				return;
			}
			ui.hideModal();
			if (res && res.warning)
				ui.addTimeLimitedNotification(null, E('p', {}, [ okMsg + ' · ' + String(res.warning) ]), 10000, 'warning');
			else
				ui.addTimeLimitedNotification(null, E('p', {}, [ okMsg ]), 3000, 'notice');
			if (typeof onDone === 'function')
				onDone();
		}).catch(function(err) {
			errEl.textContent = safeErrorText(err, _('Operation failed. Please try again.'));
			errEl.style.display = '';
		});
	}

	return m.render().then(function(mapEl) {
		var actionGroup = [];
		if (canSteer && steerCandidates.length > 0) {
			actionGroup.push(E('button', {
				'type': 'button',
				'class': 'btn zmesh-btn',
				'click': ui.createHandlerFn(m, function() {
					errEl.style.display = 'none';
					return m.save(null, true).then(function() {
						return execClientRpc({
							mac: c.mac,
							action: 'steer',
							node_id: curNode.node_id || '',
							cur_bssid: c.bssid || '',
							target_node_id: data.client.target_node || ''
						}, (_('Client') + ' ') + (c.alias || c.hostname || c.mac) + (' ' + _('has been sent an 802.11v roaming steering request')));
					}).catch(function(err) {
						errEl.textContent = safeErrorText(err, _('Please check the input field format'));
						errEl.style.display = '';
					});
				})
			}, _('Steer to Selected Node')));
		}
		if (isWifi && pinCandidates.length > 0) {
			actionGroup.push(E('button', {
				'type': 'button',
				'class': 'btn zmesh-btn',
				'click': ui.createHandlerFn(m, function() {
					errEl.style.display = 'none';
					return m.save(null, true).then(function() {
						var pn = data.client.pinned_node || '';
						var pb = data.client.pinned_band || '';
						return execClientRpc({
							mac: c.mac,
							action: 'set_pin',
							target_node_id: pn,
							pinned_band: pb
						}, (pn || pb) ? _('Client AP binding policy saved') : _('Client AP binding removed'));
					}).catch(function(err) {
						errEl.textContent = safeErrorText(err, _('Please check the input field format'));
						errEl.style.display = '';
					});
				})
			}, _('Apply AP Binding')));
		}
		if (canKick) {
			actionGroup.push(E('button', {
				'type': 'button',
				'class': 'btn zmesh-btn',
				'click': ui.createHandlerFn(m, function() {
					return execClientRpc({
						mac: c.mac,
						action: 'kick',
						node_id: curNode.node_id || '',
						cur_bssid: c.bssid || '',
						ban_sec: 30
					}, (_('Triggered client') + ' ') + (c.alias || c.hostname || c.mac) + (' ' + _('to re-associate with the optimal node')));
				})
			}, _('Kick & Reconnect')));
		}
		/* The list is a Wi-Fi MAC filter; 'lan' may be a Wi-Fi client of an AP that reports none */
		if (c.blocked || c.conn_type !== 'wired') {
			actionGroup.push(E('button', {
				'type': 'button',
				'class': 'btn ' + (c.blocked ? 'zmesh-btn' : 'cbi-button-negative zmesh-btn zmesh-btn-danger'),
				'click': ui.createHandlerFn(m, function() {
					var act = c.blocked ? 'unban' : 'ban';
					return execClientRpc({
						mac: c.mac,
						action: act,
						node_id: curNode.node_id || ''
					}, c.blocked ? ((_('Unblocked client') + ' ') + c.mac + (' ' + _('from the mesh-wide Wi-Fi blacklist'))) : ((_('Added client') + ' ') + c.mac + (' ' + _('to the mesh-wide Wi-Fi blacklist (wired access is not blocked)'))));
				})
			}, [ c.blocked ? _('Unblock Wi-Fi Access') : _('Block Wi-Fi Access') ]));
		}

		var saveBtn = E('button', {
			'type': 'button',
			'class': 'btn cbi-button-positive zmesh-btn zmesh-btn-primary',
			'click': ui.createHandlerFn(m, function() {
				errEl.style.display = 'none';
				return m.save(null, true).then(function() {
					return execClientRpc({
						mac: c.mac,
						action: 'set_alias',
						alias: data.client.alias || ''
					}, _('Client alias saved'));
				}).catch(function(err) {
					errEl.textContent = safeErrorText(err, _('Please check the input field format'));
					errEl.style.display = '';
				});
			})
		}, _('Save Remark'));

		/* ui.showModal() renders a string title as HTML; an array becomes text. */
		ui.showModal([ (_('Client Connection & Roaming Control —') + ' ') + (c.alias || c.hostname || c.mac || '') ], [
			E('div', { 'class': 'zmesh-modal' }, [
				errEl,
				E('div', { 'class': 'zmesh-sub', 'style': 'margin-bottom:10px;display:flex;align-items:center;gap:6px;flex-wrap:wrap;' }, [
					E('span', { 'style': 'font-family:var(--zmesh-mono);' }, [ 'MAC: ' + (c.mac || '-') + ' | IP: ' + (c.ip || '-') ]),
					E('span', {}, [ (_('| Current Node:') + ' ') + (curNode.alias || curNode.hostname || curNode.node_id || '-') ])
				].concat(renderClientBandPills(c))),
				c.conn_type === 'wired' ? E('div', { 'class': 'zmesh-sub', 'style': 'margin-bottom:10px;' },
					_('This client comes in through a LAN port (by cable, or behind an access point outside the mesh), so the Wi-Fi blacklist cannot stop it. To keep it off the Internet, block its MAC address with a rule for the whole device in Network → ZTE SQM, or with a firewall traffic rule from lan to wan. Neither stops traffic inside the same LAN.')) : '',
				noBlock.length ? E('div', { 'class': 'zmesh-sub', 'style': 'margin-bottom:10px;' }, [
					_('These nodes cannot keep a blocked client out:') + ' ' + noBlock.join(', ')
				]) : '',
				mapEl,
				E('div', { 'class': 'button-row', 'style': 'display:flex;gap:8px;justify-content:flex-end;align-items:center;flex-wrap:wrap;margin-top:14px;' }, [
					E('button', {
						'type': 'button',
						'class': 'btn cbi-button cbi-button-neutral zmesh-btn',
						'click': function() {
							if (typeof onCancel === 'function')
								onCancel();
							else
								ui.hideModal();
						}
					}, _('Cancel')),
					E('div', { 'style': 'display:inline-flex;gap:6px;flex-wrap:wrap;' }, actionGroup),
					saveBtn
				])
			])
		], 'cbi-modal', 'zmesh-modal-md');
	});
}

function confirmModal(title, message, confirmLabel, onConfirm, onCancel) {
	var errEl = E('div', { 'class': 'alert-message danger', 'style': 'display:none;margin-bottom:10px;' });
	var cancelBtn = E('button', {
		'type': 'button',
		'class': 'btn cbi-button-neutral zmesh-btn',
		'click': function() {
			if (typeof onCancel === 'function')
				onCancel();
			else
				ui.hideModal();
		}
	}, _('Cancel'));
	var okBtn = E('button', {
		'type': 'button',
		'class': 'btn cbi-button-negative zmesh-btn zmesh-btn-danger',
		'click': function() {
			errEl.style.display = 'none';
			okBtn.disabled = true;
			cancelBtn.disabled = true;
			var ret;
			try {
				ret = (typeof onConfirm === 'function') ? onConfirm() : null;
			} catch (e) {
				okBtn.disabled = false;
				cancelBtn.disabled = false;
				errEl.textContent = safeErrorText(e, _('Operation failed. Please try again.'));
				errEl.style.display = '';
				return;
			}
			Promise.resolve(ret).then(function(res) {
				if (res && res.ok === false) {
					okBtn.disabled = false;
					cancelBtn.disabled = false;
					errEl.textContent = res.error || _('Action failed');
					errEl.style.display = '';
					return;
				}
				ui.hideModal();
			}).catch(function(err) {
				okBtn.disabled = false;
				cancelBtn.disabled = false;
				errEl.textContent = safeErrorText(err, _('Operation failed. Please try again.'));
				errEl.style.display = '';
			});
		}
	}, [ confirmLabel || _('Confirm') ]);

	ui.showModal([ title || _('Confirm Action') ], [
		E('div', { 'class': 'zmesh-modal' }, [
			errEl,
			E('p', { 'style': 'margin:0 0 14px;white-space:pre-line;line-height:1.55;' }, [ String(message || '') ]),
			E('div', { 'class': 'button-row', 'style': 'display:flex;gap:8px;justify-content:flex-end;margin-top:14px;' }, [
				cancelBtn,
				okBtn
			])
		])
	], 'cbi-modal', 'zmesh-modal-sm');
}

function openAgentlessAdoptModal(opts, onDone, onCancel) {
	var o0 = opts || {};
	var hay = String((o0.vendor || '') + ' ' + (o0.model || '') + ' ' + (o0.proto || '')).toLowerCase();
	var initProto = o0.proto || ((/asus|aimesh|qmesh/).test(hay) ? 'aimesh' : ((/qwrt|openwrt|immortalwrt|ubus/).test(hay) ? 'owrt_ubus' : (o0.ip ? 'owrt_ubus' : 'ext-ap')));
	if (initProto === 'owrt-ubus')
		initProto = 'owrt_ubus';

	var data = {
		adopt: {
			proto: initProto,
			host: (o0.ip && o0.ip.indexOf('.') !== -1) ? o0.ip : '',
			username: 'root',
			password: '',
			port: '80'
		}
	};
	var m = new form.JSONMap(data, null);
	var s = m.section(form.NamedSection, 'adopt', 'adopt');
	var errEl = E('div', { 'class': 'alert-message danger', 'style': 'display:none;margin-bottom:10px;' });
	var o;

	o = s.option(form.ListValue, 'proto', _('Access Protocol'));
	o.value('owrt_ubus', _('QWRT / OpenWrt Zero-Inject (ubus HTTP)'));
	o.value('aimesh', _('QMesh / ASUS AiMesh Zero-Inject (Port 7788)'));
	if (o0.mac)
		o.value('ext-ap', _('Passive Wired AP (Topology Display Only)'));

	o = s.option(form.Value, 'host', _('Node IP Address'));
	o.datatype = 'ipaddr';
	o.placeholder = '192.168.1.2';
	o.rmempty = true;

	o = s.option(form.Value, 'username', _('Admin Username'));
	o.placeholder = 'root';
	o.rmempty = true;
	o.depends('proto', 'owrt_ubus');

	o = s.option(form.Value, 'password', _('Admin Password'));
	o.password = true;
	o.placeholder = _('Router admin password (held in daemon RAM only)');
	o.rmempty = true;
	o.depends('proto', 'owrt_ubus');

	o = s.option(form.Value, 'port', _('ubus HTTP Port'));
	o.datatype = 'port';
	o.placeholder = '80';
	o.rmempty = true;
	o.depends('proto', 'owrt_ubus');

	return m.render().then(function(mapEl) {
		var cancelBtn = E('button', {
			'type': 'button',
			'class': 'btn cbi-button cbi-button-neutral zmesh-btn',
			'click': function() {
				if (typeof onCancel === 'function')
					onCancel();
				else
					ui.hideModal();
			}
		}, _('Cancel'));

		var okBtn = E('button', {
			'type': 'button',
			'class': 'btn cbi-button cbi-button-positive zmesh-btn zmesh-btn-primary',
			'click': ui.createHandlerFn(m, function() {
				errEl.style.display = 'none';
				return m.save(null, true).then(function() {
					var pr = data.adopt.proto || 'owrt_ubus';
					var ipVal = String(data.adopt.host || '').trim();
					if (pr !== 'ext-ap' && !ipVal) {
						errEl.textContent = _('Please enter the node management IP address');
						errEl.style.display = '';
						return;
					}
					cancelBtn.disabled = true;
					okBtn.disabled = true;
					okBtn.classList.add('spinning');
					var adoptPayload = {
						cmd: 'enroll_ext_ap',
						proto: pr,
						host: ipVal,
						mac: o0.mac || '',
						vendor: o0.vendor || '',
						model: o0.model || '',
						username: pr === 'owrt_ubus' ? String(data.adopt.username || 'root').trim() : '',
						password: pr === 'owrt_ubus' ? String(data.adopt.password || '') : ''
					};
					if (pr === 'owrt_ubus')
						adoptPayload.port = Number(data.adopt.port || 80);
					return callMeshAction(adoptPayload).then(function(res) {
						cancelBtn.disabled = false;
						okBtn.disabled = false;
						okBtn.classList.remove('spinning');
						if (res && res.ok === false) {
							errEl.textContent = res.error || _('Zero-injection node adoption failed');
							errEl.style.display = '';
							return;
						}
						ui.hideModal();
						ui.addTimeLimitedNotification(null, E('p', {}, _('Zero-injection node adoption dispatched')), 3000, 'notice');
						if (typeof onDone === 'function')
							onDone(res);
					}).catch(function(err) {
						cancelBtn.disabled = false;
						okBtn.disabled = false;
						okBtn.classList.remove('spinning');
						errEl.textContent = safeErrorText(err, _('Operation failed. Please try again.'));
						errEl.style.display = '';
					});
				}).catch(function(err) {
					errEl.textContent = safeErrorText(err, _('Please check the input field format'));
					errEl.style.display = '';
				});
			})
		}, _('Adopt Node'));

		ui.showModal([ o0.title || _('Adopt Zero-Injection Node') ], [
			E('div', { 'class': 'zmesh-modal' }, [
				errEl,
				E('div', { 'class': 'zmesh-sub', 'style': 'margin-bottom:10px;' },
					_('Manage unmodified QWRT, OpenWrt, or ASUS AiMesh routers directly via native protocols without installing zmesh-agent on the peer firmware.')),
				mapEl,
				E('div', { 'class': 'button-row', 'style': 'display:flex;gap:8px;justify-content:flex-end;margin-top:14px;' }, [
					cancelBtn,
					okBtn
				])
			])
		], 'cbi-modal', 'zmesh-modal-sm');
	});
}

return baseclass.extend({
	ensureCss: ensureCss,
	ensureI18n: ensureI18n,
	ensureOUI: ensureOUI,
	decorateOUI: decorateOUI,
	formatSpeedShort: formatSpeedShort,
	formatWifiSpeedShort: formatWifiSpeedShort,
	getDashboard: callGetDashboard,
	getConfig: callGetConfig,
	getRoamStatus: callGetRoamStatus,
	ftRuntimePill: ftRuntimePill,
	getDiag: callGetDiag,
	saveQuick: callSaveQuick,
	saveNodeOverride: callSaveNodeOverride,
	saveAdvanced: callSaveAdvanced,
	meshAction: callMeshAction,
	rejoin: callRejoin,
	clientAction: callClientAction,
	nodeUpgrade: callNodeUpgrade,
	upgradeStatus: callUpgradeStatus,
	getAcOverview: callGetAcOverview,
	saveAcProfile: callSaveAcProfile,
	deleteAcProfile: callDeleteAcProfile,
	saveAcGroup: callSaveAcGroup,
	deleteAcGroup: callDeleteAcGroup,
	saveAcNode: callSaveAcNode,
	deleteAcNode: callDeleteAcNode,
	acReconcile: callAcReconcile,
	acRrmPlan: callAcRrmPlan,
	acPoeAction: callAcPoeAction,
	acWidsAck: callAcWidsAck,
	saveAcGuard: callSaveAcGuard,
	renderDomainBadges: renderDomainBadges,
	pill: pill,
	roleLabel: roleLabel,
	archLabel: archLabel,
	isOemStockProto: isOemStockProto,
	protoTag: protoTag,
	backhaulLabel: backhaulLabel,
	formatHostUrl: formatHostUrl,
	formatControllerUrl: formatControllerUrl,
	confirmModal: confirmModal,
	renderPortStrip: renderPortStrip,
	renderClientBandPills: renderClientBandPills,
	noBlockNodes: noBlockNodes,
	openClientActionModal: openClientActionModal,
	openAgentlessAdoptModal: openAgentlessAdoptModal,
	renderMeshTopologySvg: renderMeshTopologySvg,
	loadCoverage: loadCoverage,
	refreshCoverage: refreshCoverage,
	getTopoStyle: getTopoStyle,
	setTopoStyle: setTopoStyle,
	getTopoLayoutMode: fpMod.getLayoutMode,
	setTopoLayoutMode: fpMod.setLayoutMode,
	hasTopoPositions: hasTopoPositions,
	clearTopoPositions: clearTopoPositions,
	isTopoDragging: isTopoDragging,
	isFloorplanClientsExpanded: isFpClientsExpanded,
	setFloorplanClientsExpanded: setFpClientsExpanded,
	fpText: fpText,
	fpClientId: fpClientId,
	cleanUiText: cleanUiText,
	safeMac: safeMac,
	safeErrorText: safeErrorText,
	safeSvgHref: safeSvgHref,
	isBuiltinFallbackIcon: isBuiltinFallbackIcon,
	getFloorplanGroups: getFpGroups,
	saveFloorplanGroups: saveFpGroups,
	upsertFloorplanGroup: upsertFpGroup,
	deleteFloorplanGroup: deleteFpGroup,
	getFloorplanOverflowInfo: getFpNodeOverflowInfo,
	nextFloorplanGroupName: fpNextDefaultGroupName,
	ensureTopoStore: ensureTopoStore
});
