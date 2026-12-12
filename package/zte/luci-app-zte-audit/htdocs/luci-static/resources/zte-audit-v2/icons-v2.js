'use strict';
/*
 * Optional application icon pack, reused from luci-app-zte-sqm / zte-core.
 *
 * zte-core extracts the icon pack embedded in the user's ZOAF v3 oaf.db to
 * /tmp/run/sqm-npu-icons; luci-app-zte-sqm exposes that tmpfs directory as
 * /luci-static/resources/zte-sqm-icons.  The audit UI only reads the same
 * static sprite + apps.json mapping (app_id -> [col,row]); the firmware and
 * this repository still carry no icon assets themselves.
 *
 * If SQM is not installed / oaf.db has no icon pack, every load attempt fails
 * quietly and callers fall back to plain text labels.
 */
'require baseclass';
'require zte-audit-v2.ui as aui';

var E = aui.el;
var MAP = null;
var SPRITE = '';
var COLS = 24;
var TILE = 16;
var LOADING = false;
var READY_CBS = [];
var VERSION = '3';
var BASE = '';

/* Endpoint preference: the package's own standalone symlink first (works
 * without luci-app-zte-sqm), then the SQM package endpoint for compatibility
 * with existing installs. Both point at the same tmpfs directory populated by
 * zte-core from the user's ZOAF v3 oaf.db icon pack. */
var ENDPOINTS = [ 'zte-audit-icons/', 'zte-sqm-icons/' ];

function fetchPack(base) {
	return fetch(L.resource(base + 'apps.json') + '?v=' + VERSION)
		.then(function(r) { return r && r.ok ? r.json() : null; })
		.then(function(j) {
			if (!j || !j.apps || typeof j.apps !== 'object' || Array.isArray(j.apps))
				return null;
			var spriteUrl = L.resource(base + 'sprite.webp') + '?v=' + VERSION;
			/* The URL is generated from the static resource root, but keep the
			 * same defensive check used by luci-app-zte-sqm: it is embedded in
			 * an inline style attribute. */
			if (/['"()\\\r\n]/.test(spriteUrl))
				return null;
			var cols = Math.floor(Number(j.cols));
			var tile = Math.floor(Number(j.tile));
			return {
				base: base,
				apps: j.apps,
				sprite: spriteUrl,
				cols: (isFinite(cols) && cols >= 1 && cols <= 256) ? cols : 24,
				tile: (isFinite(tile) && tile >= 8 && tile <= 64) ? tile : 16
			};
		})
		.catch(function() { return null; });
}

function tryEndpoints(idx, onReady) {
	if (idx >= ENDPOINTS.length)
		return Promise.resolve(false);
	return fetchPack(ENDPOINTS[idx]).then(function(pack) {
		if (pack) {
			MAP = pack.apps;
			COLS = pack.cols;
			TILE = pack.tile;
			SPRITE = pack.sprite;
			BASE = pack.base;
			var cbs = READY_CBS.splice(0);
			for (var i = 0; i < cbs.length; i++) {
				try { cbs[i](); } catch (e) {}
			}
			return true;
		}
		return tryEndpoints(idx + 1, onReady);
	});
}

function load(onReady) {
	var cb = (typeof onReady === 'function') ? onReady : null;
	if (cb) {
		if (SPRITE)
			cb();
		else
			READY_CBS.push(cb);
	}
	if (LOADING || SPRITE || typeof fetch !== 'function' ||
	    typeof L === 'undefined' || !L || typeof L.resource !== 'function')
		return;
	LOADING = true;
	tryEndpoints(0).then(function() { LOADING = false; })
		.catch(function() { LOADING = false; });
}

function ready() {
	return !!SPRITE;
}

function el(appId) {
	if (!appId || !SPRITE || !MAP)
		return null;
	var key = String(appId);
	if (!Object.prototype.hasOwnProperty.call(MAP, key))
		return null;
	var pos = MAP[key];
	if (!Array.isArray(pos) || pos.length < 2)
		return null;
	var col = Number(pos[0]), row = Number(pos[1]);
	if (!isFinite(col) || !isFinite(row) || col < 0 || row < 0)
		return null;
	return E('span', {
		'class': 'zaudit-appico',
		'aria-hidden': 'true',
		'style': 'width:' + TILE + 'px;height:' + TILE + 'px;flex:0 0 ' + TILE + 'px;' +
			"background-image:url('" + SPRITE + "');" +
			'background-size:' + (COLS * TILE) + 'px auto;' +
			'background-position:-' + (col * TILE) + 'px -' + (row * TILE) + 'px;'
	});
}

return baseclass.extend({
	load: load,
	ready: ready,
	el: el,
	endpoint: function() { return BASE; }
});
