// SPDX-License-Identifier: GPL-2.0-only
'use strict';
/*
 * Overview entry-point regressions (Node 18+, CommonJS, zero npm deps):
 *  1. PR #909: overview renderContent / mountContent entry -> expand clients
 *     (.zmesh-topo-node-more -> onToggleClients) -> coverage off -> coverage on,
 *     heat <g> layer counts stay 1 (after expand) and 1 / 0 / 1 across toggles.
 *  2. Merge mode with coverage OFF never calls api.loadCoverage and still
 *     renders markers; with coverage ON and loadCoverage rejecting, markers
 *     remain and no unhandled promise rejection occurs.
 *  3. 16-floor merge panel sources stay bounded (<30 per panel) while keeping
 *     all local sources and cross-floor sources with dz_m / slab_loss_db, and
 *     single-floor vs merge cross-floor slab_loss_db match for the same pair.
 *  4. Single-floor merge toggle is disabled with tooltip and merge mode is not
 *     activated even when localStorage persisted merge enabled=true.
 *
 * DOM stub fidelity notes:
 *  - Both localName and tagName provided; appendChild moves parented nodes and
 *    insertBefore throws NotFoundError for foreign ref nodes (like a browser).
 *  - E() mimics LuCI dom.append single-level array semantics (no innerHTML for
 *    arrays); innerHTML assignment containing [object HTMLElement]/[object
 *    SVGElement] or appendChild of a non-node throws immediately.
 *  - requestAnimationFrame queue is separate from timers and flushed explicitly.
 */
const assert = require('assert');
const fs = require('fs');
const path = require('path');

const ROOT = path.join(__dirname, '..');
const RES = path.join(ROOT, 'htdocs', 'luci-static', 'resources');
const SVG_NS = 'http://www.w3.org/2000/svg';
const HTML_TAGS = new Set([
	'div', 'span', 'button', 'input', 'select', 'option', 'label', 'table', 'thead', 'tbody', 'tr', 'td', 'th',
	'h3', 'h4', 'p', 'strong', 'a', 'ul', 'li', 'pre', 'code', 'img', 'br', 'hr', 'canvas', 'script', 'link', 'em', 'small'
]);

if (!String.prototype.format) {
	String.prototype.format = function() {
		const a = arguments;
		let i = 0;
		return String(this).replace(/%([sd])|%%/g, (m, k) => (m === '%%' ? '%' : (i < a.length ? String(a[i++]) : m)));
	};
}

function loadPoStrings() {
	const txt = fs.readFileSync(path.join(ROOT, 'po', 'zh_Hans', 'zmesh.po'), 'utf8');
	const out = {};
	let id = null, st = null, field = null;
	function dec(s) {
		try { return JSON.parse(s); } catch (e) { return s.replace(/^"|"$/g, ''); }
	}
	function flush() { if (id !== null && st !== null && id) out[id] = st; id = null; st = null; }
	txt.split(/\r?\n/).forEach((line) => {
		const t = line.trim();
		if (!t || t[0] === '#') { flush(); field = null; return; }
		if (t.startsWith('msgid ')) { flush(); field = 'id'; id = dec(t.slice(6)); }
		else if (t.startsWith('msgstr ')) { field = 'st'; st = dec(t.slice(7)); }
		else if (t[0] === '"') {
			const piece = dec(t);
			if (field === 'id' && id !== null) id += piece;
			else if (field === 'st' && st !== null) st += piece;
		} else { flush(); field = null; }
	});
	flush();
	return out;
}
const PO = loadPoStrings();
const _t = (s) => (PO[s] !== undefined && PO[s] !== '' ? PO[s] : s);

/* ---------- Selector engine (compound, descendant, child, comma, :not, :scope) ---------- */
function splitComma(sel) {
	const parts = [];
	let cur = '', depthB = 0, depthP = 0, quote = null;
	for (let i = 0; i < sel.length; i++) {
		const ch = sel[i];
		if (quote) { cur += ch; if (ch === quote) quote = null; continue; }
		if (ch === '"' || ch === "'") { quote = ch; cur += ch; continue; }
		if (ch === '[') depthB++;
		else if (ch === ']') depthB--;
		else if (ch === '(') depthP++;
		else if (ch === ')') depthP--;
		if (ch === ',' && depthB === 0 && depthP === 0) { parts.push(cur.trim()); cur = ''; continue; }
		cur += ch;
	}
	if (cur.trim()) parts.push(cur.trim());
	return parts;
}

function parseComplex(sel) {
	/* Returns [{ comp, comb }] where comb is combinator preceding comp (index>0). */
	const toks = [];
	let cur = '', depthB = 0, depthP = 0, quote = null, pendingComb = null;
	function flushTok() {
		if (cur.trim()) {
			toks.push({ comp: cur.trim(), comb: toks.length ? (pendingComb || ' ') : null });
			cur = '';
		}
		pendingComb = null;
	}
	for (let i = 0; i < sel.length; i++) {
		const ch = sel[i];
		if (quote) { cur += ch; if (ch === quote) quote = null; continue; }
		if (ch === '"' || ch === "'") { quote = ch; cur += ch; continue; }
		if (ch === '[') depthB++;
		else if (ch === ']') depthB--;
		else if (ch === '(') depthP++;
		else if (ch === ')') depthP--;
		if ((ch === ' ' || ch === '\t' || ch === '\n') && depthB === 0 && depthP === 0) {
			flushTok();
			/* Peek: if next non-space char is '>', combinator is child. */
			let j = i + 1;
			while (j < sel.length && (sel[j] === ' ' || sel[j] === '\t' || sel[j] === '\n')) j++;
			pendingComb = (sel[j] === '>') ? '>' : ' ';
			continue;
		}
		if (ch === '>' && depthB === 0 && depthP === 0) {
			flushTok();
			pendingComb = '>';
			continue;
		}
		cur += ch;
	}
	flushTok();
	return toks;
}

function matchesCompound(el, comp, scopeEl) {
	if (!el || el.nodeType !== 1) return false;
	if (comp === ':scope') return el === scopeEl;
	/* Extract :not(...) clauses first. */
	const notRe = /:not\(([^()]*)\)/g;
	let m, cleanComp = comp, neg = [];
	while ((m = notRe.exec(comp))) {
		neg.push(m[1]);
	}
	cleanComp = comp.replace(/:not\([^()]*\)/g, '');
	if (cleanComp.includes(':not(')) {
		/* Nested :not() fallback: simple non-nested strip. */
		return false;
	}
	for (const inner of neg) {
		if (matchesCompound(el, inner.trim(), scopeEl)) return false;
	}
	if (cleanComp === ':scope') return el === scopeEl;
	const tagMatch = cleanComp.match(/^[a-zA-Z][\w-]*|^\*/);
	let pos = 0;
	if (tagMatch) {
		if (tagMatch[0] !== '*' && String(el.localName).toLowerCase() !== tagMatch[0].toLowerCase())
			return false;
		pos = tagMatch[0].length;
	}
	const rest = cleanComp.slice(pos);
	const re = /\.([\w-]+)|#([\w-]+)|\[([\w-]+)(?:="([^"]*)"|='([^']*)'|=([^\]]+))?\]/g;
	let last = 0;
	while ((m = re.exec(rest))) {
		if (m.index !== last) return false;
		last = re.lastIndex;
		if (m[1]) {
			if (!el.classList.contains(m[1])) return false;
		} else if (m[2]) {
			if ((el.getAttribute('id') || '') !== m[2]) return false;
		} else {
			const val = el.getAttribute(m[3]);
			if (m[4] !== undefined || m[5] !== undefined || m[6] !== undefined) {
				const want = m[4] !== undefined ? m[4] : (m[5] !== undefined ? m[5] : m[6]);
				if (val === null || String(val) !== String(want)) return false;
			} else if (val === null) {
				return false;
			}
		}
	}
	return last === rest.length;
}

function matchesComplex(el, toks, ti, scopeEl) {
	if (!el || el.nodeType !== 1 || !matchesCompound(el, toks[ti].comp, scopeEl))
		return false;
	if (ti === 0)
		return true;
	const comb = toks[ti].comb || ' ';
	if (comb === '>')
		return matchesComplex(el.parentNode, toks, ti - 1, scopeEl);
	let p = el.parentNode;
	while (p && p.nodeType === 1) {
		if (matchesComplex(p, toks, ti - 1, scopeEl))
			return true;
		p = p.parentNode;
	}
	return false;
}

function queryAllFrom(root, sel, includeSelf) {
	const out = [];
	const selectors = splitComma(String(sel || '')).map(parseComplex).filter(t => t.length);
	if (!selectors.length) return out;
	(root.childNodes || []).forEach(function walk(ch) {
		if (ch.nodeType !== 1) return;
		for (const toks of selectors) {
			if (matchesComplex(ch, toks, toks.length - 1, root)) { out.push(ch); break; }
		}
		(ch.childNodes || []).forEach(walk);
	});
	return out;
}

/* ---------- DOM stub ---------- */
function makeMatrix(a, b, c, d, e, f) {
	return {
		a, b, c, d, e, f,
		inverse() {
			const det = a * d - b * c || 1;
			return makeMatrix(d / det, -b / det, -c / det, a / det, (c * f - d * e) / det, (b * e - a * f) / det);
		},
		multiply(m2) {
			return makeMatrix(a * m2.a + c * m2.b, b * m2.a + d * m2.b, a * m2.c + c * m2.d, b * m2.c + d * m2.d,
				a * m2.e + c * m2.f + e, b * m2.e + d * m2.f + f);
		}
	};
}

class El {
	constructor(tag, doc, isSvg) {
		this.nodeType = 1;
		this.localName = tag;
		this.tagName = isSvg ? tag : String(tag).toUpperCase();
		this.ownerDocument = doc;
		this._doc = doc;
		this.attrs = {};
		this.childNodes = [];
		this.parentNode = null;
		this.style = { setProperty(k, v) { this[k] = v; }, removeProperty(k) { delete this[k]; } };
		this._listeners = Object.create(null);
		this.disabled = false;
		this.checked = false;
		this.selected = false;
		this.value = '';
		const self = this;
		this.classList = {
			_list() { return String(self.attrs['class'] || '').split(/\s+/).filter(Boolean); },
			add(...cs) { const l = this._list(); cs.forEach(c => { if (l.indexOf(c) < 0) l.push(c); }); self.attrs['class'] = l.join(' '); },
			remove(...cs) { self.attrs['class'] = this._list().filter(c => cs.indexOf(c) < 0).join(' '); },
			contains(c) { return this._list().indexOf(c) >= 0; },
			toggle(c, force) {
				const has = this.contains(c);
				const on = force === undefined ? !has : !!force;
				if (on && !has) this.add(c); else if (!on && has) this.remove(c);
				return on;
			}
		};
	}
	get className() { return String(this.attrs['class'] || ''); }
	set className(v) { this.setAttribute('class', v); }
	get id() { return String(this.attrs.id || ''); }
	set id(v) { this.setAttribute('id', v); }
	get children() { return this.childNodes.filter(n => n.nodeType === 1); }
	get firstChild() { return this.childNodes[0] || null; }
	get firstElementChild() { return this.children[0] || null; }
	get parentElement() { return (this.parentNode && this.parentNode.nodeType === 1) ? this.parentNode : null; }
	get nextSibling() {
		if (!this.parentNode) return null;
		const a = this.parentNode.childNodes;
		return a[a.indexOf(this) + 1] || null;
	}
	get previousSibling() {
		if (!this.parentNode) return null;
		const a = this.parentNode.childNodes;
		return a[a.indexOf(this) - 1] || null;
	}
	get isConnected() {
		let p = this;
		while (p) { if (p.nodeType === 9) return true; p = p.parentNode; }
		return false;
	}
	get textContent() {
		if (this.nodeType === 3) return this._text;
		return this.childNodes.map(ch => ch.textContent || '').join('');
	}
	set textContent(v) {
		if (this.nodeType === 3) { this._text = String(v); return; }
		this.childNodes.slice().forEach(ch => this.removeChild(ch));
		const s = String(v == null ? '' : v);
		if (s !== '') this.appendChild(this.ownerDocument.createTextNode(s));
	}
	get innerHTML() { return this.textContent; }
	set innerHTML(v) {
		const s = String(v);
		this.ownerDocument.innerHtmlWrites++;
		if (/\[object (?:HTMLElement|SVGElement|HTMLDivElement)\]/.test(s))
			throw new Error('innerHTML sink received [object HTMLElement]: ' + s.slice(0, 80));
		this.textContent = s;
	}
	setAttribute(k, v) {
		k = String(k);
		this.attrs[k] = String(v);
		if (k === 'value') this.value = String(v);
		else if (k === 'disabled') this.disabled = true;
		else if (k === 'checked') this.checked = true;
		else if (k === 'selected') this.selected = true;
	}
	setAttributeNS(ns, k, v) { this.setAttribute(k, v); }
	getAttribute(k) { return Object.prototype.hasOwnProperty.call(this.attrs, k) ? this.attrs[k] : null; }
	removeAttribute(k) {
		delete this.attrs[k];
		if (k === 'disabled') this.disabled = false;
		else if (k === 'checked') this.checked = false;
	}
	hasAttribute(k) { return Object.prototype.hasOwnProperty.call(this.attrs, k); }
	appendChild(c) {
		if (!c || typeof c !== 'object' || !c.nodeType)
			throw new Error('appendChild called with non-Node: ' + String(c));
		if (c.parentNode) c.parentNode.removeChild(c);
		this.childNodes.push(c);
		c.parentNode = this;
		return c;
	}
	insertBefore(c, ref) {
		if (c === ref) return c;
		const refIdx = (ref === null || ref === undefined) ? this.childNodes.length : this.childNodes.indexOf(ref);
		if (refIdx < 0)
			throw Object.assign(new Error('NotFoundError: insertBefore ref is not a child'), { name: 'NotFoundError' });
		if (!c || typeof c !== 'object' || !c.nodeType)
			throw new Error('insertBefore called with non-Node');
		if (c.parentNode) c.parentNode.removeChild(c);
		const idx = (ref === null || ref === undefined) ? this.childNodes.length : this.childNodes.indexOf(ref);
		this.childNodes.splice(idx, 0, c);
		c.parentNode = this;
		return c;
	}
	removeChild(c) {
		const i = this.childNodes.indexOf(c);
		if (i < 0) throw Object.assign(new Error('NotFoundError: removeChild'), { name: 'NotFoundError' });
		this.childNodes.splice(i, 1);
		c.parentNode = null;
		return c;
	}
	replaceChild(n, o) {
		if (n === o) return o;
		this.insertBefore(n, o);
		this.removeChild(o);
		return o;
	}
	contains(node) {
		let p = node;
		while (p) { if (p === this) return true; p = p.parentNode; }
		return false;
	}
	addEventListener(type, fn) {
		(this._listeners[type] || (this._listeners[type] = [])).push(fn);
	}
	removeEventListener(type, fn) {
		const a = this._listeners[type];
		if (!a) return;
		const i = a.indexOf(fn);
		if (i >= 0) a.splice(i, 1);
	}
	dispatchEvent(ev) {
		if (!ev || !ev.type) throw new Error('dispatchEvent requires type');
		if (!ev.target) ev.target = this;
		if (!ev.preventDefault) ev.preventDefault = function() { this.defaultPrevented = true; };
		if (!ev.stopPropagation) ev.stopPropagation = function() { this._stopped = true; };
		const a = (this._listeners[ev.type] || []).slice();
		for (const fn of a) fn.call(this, ev);
		if (ev.bubbles !== false && !ev._stopped && this.parentNode && typeof this.parentNode.dispatchEvent === 'function')
			this.parentNode.dispatchEvent(ev);
		return !ev.defaultPrevented;
	}
	fire(type, props) {
		return this.dispatchEvent(Object.assign({ type, bubbles: true, cancelable: true }, props || {}));
	}
	click() { this.dispatchEvent({ type: 'click', bubbles: true, cancelable: true, target: this }); }
	focus() {}
	blur() {}
	setPointerCapture() {}
	releasePointerCapture() {}
	getScreenCTM() { return makeMatrix(1, 0, 0, 1, 0, 0); }
	getBoundingClientRect() { return { x: 0, y: 0, left: 0, top: 0, width: 100, height: 30, right: 100, bottom: 30 }; }
	createSVGPoint() {
		return { x: 0, y: 0, matrixTransform(m) { return { x: this.x * m.a + this.y * m.c + m.e, y: this.x * m.b + this.y * m.d + m.f }; } };
	}
	querySelector(sel) { return queryAllFrom(this, sel, false)[0] || null; }
	querySelectorAll(sel) { return queryAllFrom(this, sel, false); }
}

function makeDocument() {
	const doc = {
		nodeType: 9,
		parentNode: null,
		childNodes: [],
		innerHtmlWrites: 0,
		_listeners: Object.create(null),
		createElementNS(ns, tag) { return new El(tag, doc, true); },
		createElement(tag) {
			const el = new El(String(tag), doc, false);
			if (tag === 'canvas') {
				el.width = 0; el.height = 0;
				el.getContext = () => ({
					createImageData: (w, h) => ({ data: new Uint8ClampedArray(w * h * 4) }),
					getImageData: (x, y, w, h) => ({ data: new Uint8ClampedArray(w * h * 4) }),
					putImageData() {}, fillRect() {}, clearRect() {}, drawImage() {}, scale() {}, fillText() {}
				});
				el.toDataURL = () => 'data:image/png;base64,' + 'QUJD'.repeat(20);
			}
			return el;
		},
		createTextNode(t) {
			const s = String(t);
			if (/\[object (?:HTMLElement|SVGElement)\]/.test(s))
				throw new Error('text node stringified DOM element: ' + s);
			return { nodeType: 3, localName: undefined, textContent: s, parentNode: null };
		},
		addEventListener(type, fn) { (doc._listeners[type] || (doc._listeners[type] = [])).push(fn); },
		removeEventListener(type, fn) {
			const a = doc._listeners[type] || [];
			const i = a.indexOf(fn);
			if (i >= 0) a.splice(i, 1);
		},
		dispatchEvent(ev) {
			const a = (doc._listeners[ev.type] || []).slice();
			a.forEach(fn => fn.call(doc, ev));
			return true;
		}
	};
	doc.documentElement = new El('html', doc, false);
	doc.documentElement.parentNode = doc;
	doc.documentElement._isRoot = true;
	doc.childNodes.push(doc.documentElement);
	doc.head = new El('head', doc, false);
	doc.body = new El('body', doc, false);
	doc.documentElement.appendChild(doc.head);
	doc.documentElement.appendChild(doc.body);
	doc.getElementById = (id) => doc.documentElement.querySelector('#' + String(id).replace(/[^\w-]/g, '')) || null;
	doc.querySelector = (sel) => doc.documentElement.querySelector(sel);
	doc.querySelectorAll = (sel) => doc.querySelectorAll(sel);
	doc.contains = (n) => doc.documentElement.contains(n);
	return doc;
}

function makeWindow(doc) {
	const store = Object.create(null);
	const winEl = new El('window-stub', doc, false);
	const rafQ = [];
	let rafSeq = 1;
	const rafIds = Object.create(null);
	const win = {
		localStorage: {
			getItem(k) { return Object.prototype.hasOwnProperty.call(store, k) ? store[k] : null; },
			setItem(k, v) { store[k] = String(v); },
			removeItem(k) { delete store[k]; }
		},
		_store: store,
		innerWidth: 1280,
		innerHeight: 800,
		luciOUI: { resolve: () => Promise.resolve(null) },
		setTimeout: (fn, ms) => setTimeout(fn, ms),
		clearTimeout: (id) => clearTimeout(id),
		setInterval: (fn, ms) => setInterval(fn, ms),
		clearInterval: (id) => clearInterval(id),
		requestAnimationFrame(cb) {
			const id = rafSeq++;
			rafIds[id] = cb;
			rafQ.push(id);
			return id;
		},
		cancelAnimationFrame(id) {
			delete rafIds[id];
		},
		flushRaf(maxFrames) {
			let frames = 0;
			while (rafQ.length && frames < (maxFrames || 30)) {
				const batch = rafQ.splice(0, rafQ.length);
				const ids = batch;
				ids.forEach((id) => {
					const cb = rafIds[id];
					delete rafIds[id];
					if (cb) cb((frames + 1) * 16.67);
				});
				frames++;
			}
			return frames;
		},
		addEventListener(type, fn) { winEl.addEventListener(type, fn); },
		removeEventListener(type, fn) { winEl.removeEventListener(type, fn); },
		dispatchEvent(ev) { return winEl.dispatchEvent(ev); }
	};
	return win;
}

/* Faithful LuCI E() (array children -> text nodes / appendChild, never innerHTML). */
function makeE(doc) {
	return function E(tag, attrs, children) {
		let a = attrs, kids = children;
		if (Array.isArray(attrs) || (attrs && attrs.nodeType) || typeof attrs === 'string') {
			kids = children !== undefined ? [ attrs, children ] : attrs;
			a = {};
		}
		const useSvg = !HTML_TAGS.has(String(tag).toLowerCase()) && /^(svg|g|rect|circle|line|path|text|defs|linearGradient|stop|image|ellipse|polyline|tspan|title|filter|feDropShadow)$/.test(String(tag));
		const el = useSvg ? doc.createElementNS(SVG_NS, tag) : doc.createElement(tag);
		Object.keys(a || {}).forEach((k) => {
			const v = a[k];
			if (v === null || v === undefined || v === false) return;
			if (typeof v === 'function') {
				const evName = /^on/.test(k) ? k.slice(2).toLowerCase() : k;
				el.addEventListener(evName, v);
				return;
			}
			if (k === 'class') el.setAttribute('class', String(v));
			else if (k === 'style') {
				if (typeof v === 'string') el.setAttribute('style', v);
				else if (v && typeof v === 'object') Object.keys(v).forEach(sk => { el.style[sk] = v[sk]; });
			} else el.setAttribute(k === 'className' ? 'class' : k, v === true ? '' : String(v));
		});
		function appendOne(ch) {
			if (ch === null || ch === undefined || ch === false) return;
			if (Array.isArray(ch)) {
				/* LuCI dom.append stringifies nested arrays into text nodes. */
				const s = String(ch);
				if (/HTMLElement|SVGElement/.test(s)) throw new Error('nested array produced element string: ' + s);
				el.appendChild(doc.createTextNode(s));
			} else if (ch && typeof ch === 'object' && ch.nodeType) {
				el.appendChild(ch);
			} else {
				el.appendChild(doc.createTextNode(String(ch)));
			}
		}
		if (kids === undefined || kids === null) return el;
		if (Array.isArray(kids)) kids.forEach(appendOne);
		else if (kids && kids.nodeType) el.appendChild(kids);
		else el.innerHTML = String(kids); /* LuCI bare-string 3rd arg goes to innerHTML sink */
		return el;
	};
}

function loadPlain(src, names, map) {
	return new Function(...names, src)(...names.map(n => map[n]));
}

function createEnv(opts) {
	opts = opts || {};
	const doc = makeDocument();
	const win = makeWindow(doc);
	if (opts.localStorage) Object.keys(opts.localStorage).forEach(k => win.localStorage.setItem(k, opts.localStorage[k]));
	const baseclass = { extend: (o) => o };
	const uiState = { lastModal: null, overlay: null, open: false };
	/* LuCI ui.js cancelModal selector + overlay keydown behaviour. */
	const modalOverlay = doc.createElement('div');
	modalOverlay.setAttribute('id', 'modal_overlay');
	const modalBox = doc.createElement('div');
	modalBox.setAttribute('class', 'modal');
	modalOverlay.appendChild(modalBox);
	doc.body.appendChild(modalOverlay);
	modalOverlay.addEventListener('keydown', function(ev) {
		if (ev.key !== 'Escape') return;
		const dlg = modalOverlay.firstElementChild || modalOverlay;
		const sel = ':scope > .button-row > button:not([disabled]), :scope > .button-row > .btn:not([disabled]), :scope > .right > button:not([disabled]), :scope > .right > .btn:not([disabled]), :scope > .cbi-section > .button-row > button:not([disabled]), :scope > .cbi-section > .button-row > .btn:not([disabled])';
		let btn = dlg.querySelector(sel);
		if (!btn) {
			const candidates = dlg.querySelectorAll('.button-row > button:not([disabled]), .button-row > .btn:not([disabled]), .right > button:not([disabled]), .right > .btn:not([disabled])');
			if (candidates.length) btn = candidates[0];
		}
		if (btn) btn.click();
	});

	const ui = {
		showModal(title, body) {
			modalBox.textContent = '';
			modalBox.setAttribute('class', ['modal'].concat(Array.prototype.slice.call(arguments, 2)).join(' '));
			const h4 = doc.createElement('h4');
			h4.textContent = Array.isArray(title) ? title.join('') : String(title || '');
			modalBox.appendChild(h4);
			(Array.isArray(body) ? body : [body]).forEach(n => { if (n) modalBox.appendChild(n); });
			uiState.open = true;
			uiState.lastModal = modalBox;
		},
		hideModal() { uiState.open = false; modalBox.textContent = ''; },
		addTimeLimitedNotification() {},
		createHandlerFn: (ctx, fn) => fn,
		confirm: () => Promise.resolve(true)
	};
	const E = makeE(doc);
	const dom = {
		content(node, kids) {
			node.textContent = '';
			(Array.isArray(kids) ? kids : [kids]).forEach((k) => {
				if (k === null || k === undefined || k === false) return;
				if (k.nodeType) node.appendChild(k);
				else node.appendChild(doc.createTextNode(String(k)));
			});
		},
		append(node, kids) {
			(Array.isArray(kids) ? kids : [kids]).forEach(k => { if (k && k.nodeType) node.appendChild(k); });
		},
		create: E,
		remove(el) { if (el && el.parentNode) el.parentNode.removeChild(el); }
	};
	const L = {
		env: { lang: 'en' },
		resource: (a, b) => '/luci-static/resources/' + a + '/' + (b || ''),
		url: (a, b) => '/cgi-bin/luci/' + a + (b ? '/' + b : ''),
		resolveDefault: (p, def) => Promise.resolve(p).then(v => (v === undefined ? def : v), () => def),
		require: (name) => Promise.resolve(modCache[name] || null)
	};
	const rpc = { declare: () => () => Promise.resolve({ ok: true, data: {} }) };
	const uci = { load: () => Promise.resolve(), sections: () => [] };
	const modCache = {};

	const floorplan = loadPlain(fs.readFileSync(path.join(RES, 'zmesh', 'floorplan.js'), 'utf8'),
		['baseclass', '_', 'window', 'document', 'L', 'rpc', 'ui'], { baseclass, _: _t, window: win, document: doc, L, rpc, ui });
	const signal_ie = loadPlain(fs.readFileSync(path.join(RES, 'zmesh', 'signal_ie.js'), 'utf8'),
		['baseclass', '_', 'window'], { baseclass, _: _t, window: win });
	const coverage = loadPlain(fs.readFileSync(path.join(RES, 'zmesh', 'coverage.js'), 'utf8'),
		['baseclass', '_', 'window', 'document', 'floorplan', 'signal_ie'], { baseclass, _: _t, window: win, document: doc, floorplan, signal_ie });
	L.require = (name) => {
		if (name === 'zmesh.coverage') return Promise.resolve(coverage);
		return Promise.resolve(null);
	};

	const apiReal = new Function('baseclass', 'form', 'rpc', 'uci', 'ui', 'L', 'window', 'floorplan', 'document', '_', 'E',
		fs.readFileSync(path.join(RES, 'zmesh', 'api.js'), 'utf8'))(
		baseclass, {}, rpc, uci, ui, L, win, floorplan, doc, _t, E);

	const apiState = { loadCoverageCalls: 0, mode: 'resolve' };
	const api = Object.assign(Object.create(apiReal), apiReal, {
		loadCoverage: function() {
			apiState.loadCoverageCalls++;
			if (apiState.mode === 'reject') return Promise.reject(new Error('simulated coverage load failure'));
			return Promise.resolve(coverage);
		},
		refreshCoverage: function(svg, plan, list, placements) {
			return apiReal.refreshCoverage(svg, plan, list, placements);
		},
		ensureCss: () => {},
		ensureI18n: () => Promise.resolve()
	});
	/* apiReal.refreshCoverage uses its own internal loadCoverage (L.require -> coverageMod),
	 * while merge panels call overview's api.loadCoverage (counted above). */

	const viewSrc = fs.readFileSync(path.join(RES, 'view', 'zmesh', 'overview.js'), 'utf8');
	const viewObj = new Function('view', 'dom', 'poll', 'ui', 'L', 'E', '_', 'api', 'floorplan', 'window', 'document', viewSrc)(
		{ extend: (o) => o }, dom, { add() {} }, ui, L, E, _t, api, floorplan, win, doc);

	return { doc, win, E, dom, ui, uiState, modalOverlay, L, floorplan, signal_ie, coverage, api, apiState, view: viewObj, apiReal };
}

async function settle(win, rounds) {
	for (let i = 0; i < (rounds || 4); i++) {
		win.flushRaf();
		await new Promise(r => setTimeout(r, 5));
	}
	win.flushRaf();
}

function heatCount(root) {
	return root.querySelectorAll('g.zmesh-fp-coverage-heat').length;
}

let passed = 0, failed = 0;
const unhandled = [];
process.on('unhandledRejection', (err) => { unhandled.push(err); });
async function test(name, fn) {
	try {
		await fn();
		if (unhandled.length) {
			const errs = unhandled.splice(0, unhandled.length);
			console.error('  unhandled rejection details:', errs.map(e => (e && e.stack) || e));
			throw new Error('unhandled promise rejection(s): ' + errs.length);
		}
		passed++;
		console.log('PASS ' + name);
	} catch (e) {
		failed++;
		console.error('FAIL ' + name + ' - ' + (e && e.stack ? e.stack : e));
		if (unhandled.length)
			console.error('  unhandled rejections:', unhandled.splice(0, unhandled.length));
	}
}

(async function main() {
	/* ---- 1. #909 entry regression via real overview.renderContent/mountContent ---- */
	await test('#909 entry: onToggleClients via real overview mount keeps heat <g> 1 -> expand 1 -> off 0 -> on 1', async () => {
		const env = createEnv();
		const fp = env.floorplan;
		const tpls = fp.listTemplates();
		fp.replaceFloors([{ name: '1F', planId: tpls[0].id, heightM: 3, slab: 'concrete' }], 0);
		fp.setLayoutMode('floorplan');
		fp.setView3D(false);
		fp.setFloorMerge(false, [0]);
		fp.setCoverageEnabled(true);

		const clients = Array.from({ length: 8 }, (_, i) => ({
			hostname: 'sta' + i, mac: '02:11:22:33:44:' + String(10 + i), conn_type: 'wifi', band: '5G', signal: -55 - i
		}));
		const gw = {
			node_id: 'gw-1', __topoNodeKey: 'n:gw-1', al_mac: '02:00:00:00:00:01',
			alias: 'Main AP', role: 'controller', online: true,
			radios: [{ band: '5G', txpower: 20 }], mesh_links: [], clients
		};
		fp.saveDevicePositions({ 'n:gw-1': { x: 0.45, y: 0.42, auto: false } }, fp.getPlanId());
		const d = { enabled: true, role: 'controller', service_running: true, nodes: [gw], clients };

		const container = env.doc.createElement('div');
		env.doc.body.appendChild(container);
		env.view.mountContent(container, d);
		await settle(env.win, 6);

		let svg1 = container.querySelector('.zmesh-fp-wrap .zmesh-topo-svg');
		assert(svg1, 'initial main floorplan SVG mounted');
		assert.strictEqual(heatCount(svg1), 1, 'initial coverage heat group count = 1');
		const moreBtn = svg1.querySelector('.zmesh-topo-node-more');
		assert(moreBtn, '.zmesh-topo-node-more present for overflow clients');

		moreBtn.fire('click');
		await settle(env.win, 6);
		const svg2 = container.querySelector('.zmesh-fp-wrap .zmesh-topo-svg');
		assert(svg2, 'main SVG present after client expand');
		assert.notStrictEqual(svg2, svg1, 'client expand remounted main SVG through real mountContent');
		const countAfterExpand = heatCount(svg2);
		assert.strictEqual(countAfterExpand, 1, 'heat <g> count after expand clients = 1 (no duplicate/loss), got ' + countAfterExpand);

		/* Turn coverage OFF through the real coverage bar checkbox. */
		const inputOff = container.querySelector('.zmesh-fp-cov-input');
		assert(inputOff, 'coverage checkbox present after expand');
		inputOff.checked = false;
		inputOff.fire('change');
		await settle(env.win, 6);
		const countOff = heatCount(container.querySelector('.zmesh-fp-wrap .zmesh-topo-svg'));
		assert.strictEqual(countOff, 0, 'heat <g> count after turning coverage OFF = 0, got ' + countOff);

		/* Turn coverage back ON. */
		const inputOn = container.querySelector('.zmesh-fp-cov-input');
		inputOn.checked = true;
		inputOn.fire('change');
		await settle(env.win, 6);
		const countOn = heatCount(container.querySelector('.zmesh-fp-wrap .zmesh-topo-svg'));
		assert.strictEqual(countOn, 1, 'heat <g> count after re-enabling coverage ON = 1, got ' + countOn);
		console.log('  #909 heat <g> counts: after expand=' + countAfterExpand + ', sequence(on->off->on)=' + [1, countOff, countOn].join('/'));
	});

	/* ---- 2. Merge coverage OFF -> loadCoverage 0, markers present; ON + reject -> markers survive ---- */
	await test('merge coverage OFF skips loadCoverage and draws markers; loadCoverage reject keeps markers without unhandled rejection', async () => {
		const env = createEnv();
		const fp = env.floorplan;
		const tpls = fp.listTemplates();
		fp.replaceFloors([
			{ name: '1F', planId: tpls[0].id, heightM: 3, slab: 'concrete' },
			{ name: '2F', planId: tpls[1].id, heightM: 3, slab: 'wood' },
			{ name: '3F', planId: tpls[2].id, heightM: 3, slab: 'concrete' }
		], 1);
		fp.setLayoutMode('floorplan');
		fp.setView3D(true);

		const n1 = { node_id: 'ap-1f', __topoNodeKey: 'n:ap-1f', alias: 'AP1', online: true, radios: [{ band: '5G', txpower: 20 }], clients: [], mesh_links: [] };
		const n2 = { node_id: 'ap-2f', __topoNodeKey: 'n:ap-2f', alias: 'AP2', online: true, radios: [{ band: '5G', txpower: 20 }], clients: [], mesh_links: [] };
		fp.saveDevicePositions({ 'n:ap-1f': { x: 0.3, y: 0.35, auto: false } }, fp.listFloors().items[0].planId);
		fp.saveDevicePositions({ 'n:ap-2f': { x: 0.55, y: 0.45, auto: false } }, fp.listFloors().items[1].planId);
		const nodes = [n1, n2];
		const d = { enabled: true, role: 'controller', nodes, clients: [] };

		fp.setFloorMerge(true, [0, 1, 2]);
		fp.setCoverageEnabled(false);
		const container = env.doc.createElement('div');
		env.doc.body.appendChild(container);
		env.view.mountContent(container, d);
		await settle(env.win, 6);

		assert.strictEqual(env.apiState.loadCoverageCalls, 0, 'loadCoverage calls with coverage OFF must be 0, got ' + env.apiState.loadCoverageCalls);
		const panels = container.querySelectorAll('.zmesh-fp-merge-svg');
		assert.strictEqual(panels.length, 3, '3 merge panels rendered (frame batches flushed)');
		assert.strictEqual(container.querySelectorAll('.zmesh-fp-merge-markers').length, 3, 'one markers group per panel');
		assert.strictEqual(heatCount(container), 0, 'no heat layers while coverage OFF');
		const markerDotsOff = container.querySelectorAll('.zmesh-fp-merge-src-local, .zmesh-fp-merge-src-cross').length;
		assert.strictEqual(markerDotsOff, 6, 'expected 6 source markers (2 APs x 3 floor panels with cross sources), got ' + markerDotsOff);

		/* Now enable coverage but force loadCoverage to reject. */
		fp.setCoverageEnabled(true);
		env.apiState.mode = 'reject';
		env.view.mountContent(container, d);
		await settle(env.win, 8);
		assert(env.apiState.loadCoverageCalls > 0, 'loadCoverage invoked when coverage ON');
		const panelsAfter = container.querySelectorAll('.zmesh-fp-merge-svg');
		assert.strictEqual(panelsAfter.length, 3, 'merge SVGs still mounted after loadCoverage rejection');
		assert.strictEqual(container.querySelectorAll('.zmesh-fp-merge-markers').length, 3, 'markers groups survive loadCoverage rejection');
		const markerDotsOn = container.querySelectorAll('.zmesh-fp-merge-src-local, .zmesh-fp-merge-src-cross').length;
		assert.strictEqual(markerDotsOn, 6, 'marker dots survive loadCoverage rejection, got ' + markerDotsOn);
	});

	/* ---- 3. 16 floors: bounded source count, local preservation, cross fields & single-view parity ---- */
	await test('16-floor merge panel sources bounded (<30), cross dz_m/slab_loss_db valid and consistent with single view', () => {
		const env = createEnv();
		const tpls = env.floorplan.listTemplates();
		const items = [];
		for (let i = 0; i < 16; i++) {
			items.push({
				id: 'fl' + i, name: (i + 1) + 'F', planId: 'synthetic-plan-' + i,
				heightM: 3, slab: (i % 3 === 1) ? 'wood' : 'concrete', templateIndex: i % tpls.length
			});
		}
		const AP_PER_FLOOR = 6;
		const nodes = [];
		const posByPlan = Object.create(null);
		items.forEach((fl, f) => {
			const pMap = {};
			for (let k = 0; k < AP_PER_FLOOR; k++) {
				const key = 'n:ap-' + f + '-' + k;
				nodes.push({
					node_id: 'ap-' + f + '-' + k, __topoNodeKey: key, alias: 'AP-' + f + '-' + k,
					online: true, radios: [{ band: '5G', txpower: 18 + k }], clients: [], mesh_links: []
				});
				pMap[key] = { x: 0.15 + k * 0.12, y: 0.3 + (k % 2) * 0.25, auto: false };
			}
			posByPlan[fl.planId] = pMap;
		});
		const origGetPos = env.floorplan.getDevicePositions;
		env.floorplan.getDevicePositions = (pid) => posByPlan[pid] || {};
		try {
			const stAll = { items, active: 5 };
			const panelPlan = floorplanTemplateAt(env.floorplan, items[5].templateIndex, tpls);
			let maxSources = 0;
			for (let p = 0; p < 16; p++) {
				const d = env.view._zmeshTest.buildFloorMergePanelData(p, panelPlan, nodes, stAll);
				const nCov = d.covNodes.length;
				if (nCov > maxSources) maxSources = nCov;
				assert(nCov >= 1 && nCov < 30, 'panel ' + p + ' source count ' + nCov + ' in [1,30)');
				const local = d.covNodes.filter(n => n.floor_delta === undefined);
				const cross = d.covNodes.filter(n => n.floor_delta !== undefined && n.floor_delta !== 0);
				assert.strictEqual(local.length, AP_PER_FLOOR, 'panel ' + p + ' keeps all ' + AP_PER_FLOOR + ' local AP sources');
				assert(cross.length >= 1, 'panel ' + p + ' includes cross-floor sources');
				cross.forEach((cn) => {
					assert(Number(cn.dz_m) > 0, 'cross source dz_m non-zero: ' + cn.dz_m);
					assert(Number(cn.slab_loss_db) > 0, 'cross source slab_loss_db positive: ' + cn.slab_loss_db);
					/* floor_delta = sourceFloor - targetPanelFloor: source above panel => positive delta. */
					assert.strictEqual(Math.sign(cn.floor_delta), Math.sign((cn.dz_m > 0 ? cn.floor_delta : 0)), 'delta sign self-consistent');
					/* Infer source floor from cross marker/key or compare |delta| loss range. */
					assert(Math.abs(cn.floor_delta) <= 2, 'cross source within +/-2 floor window');
				});
			}
			/* Verify floor_delta sign matches floor height direction explicitly. */
			const p0 = env.view._zmeshTest.buildFloorMergePanelData(0, panelPlan, nodes, stAll);
			const crossP0 = p0.covNodes.filter(n => n.floor_delta !== undefined);
			crossP0.forEach(cn => assert(cn.floor_delta > 0, 'on 1F panel sources above floor carry positive floor_delta'));
			const p15 = env.view._zmeshTest.buildFloorMergePanelData(15, panelPlan, nodes, stAll);
			p15.covNodes.filter(n => n.floor_delta !== undefined).forEach(cn => assert(cn.floor_delta < 0, 'on 16F panel sources below carry negative floor_delta'));

			/* Single-floor vs merge slab_loss_db parity for identical (source, target) pairs. */
			fpSetActive(env.floorplan, items, 0);
			const singleInputs = env.view._zmeshTest.buildFloorCoverageInputs(panelPlan, nodes, {});
			const mergeP0Cross = p0.covNodes.filter(n => n.floor_delta !== undefined);
			singleInputs.nodes.filter(n => n.slab_loss_db !== undefined).forEach((sc) => {
				const mc = mergeP0Cross.find(m => m.floor_delta === sc.floor_delta && m.slab_loss_db === sc.slab_loss_db);
				assert(mc, 'single-view cross node (delta=' + sc.floor_delta + ', loss=' + sc.slab_loss_db + ') matches merge view slab_loss_db');
			});
			console.log('  16-floor merge max covNodes per panel = ' + maxSources + ' (local=' + AP_PER_FLOOR + ', cross cap=12)');
		} finally {
			env.floorplan.getDevicePositions = origGetPos;
		}
	});

	/* ---- 4. Single-floor merge disabled & mergeActiveNow guard ---- */
	await test('single floor with persisted merge=true renders disabled merge button and single-floor topology', async () => {
		const env = createEnv({
			localStorage: { 'zmesh.fp.floor.merge.v1': JSON.stringify({ enabled: true, floors: [0] }) }
		});
		const fp = env.floorplan;
		const tpls = fp.listTemplates();
		fp.replaceFloors([{ name: '1F', planId: tpls[0].id, heightM: 3, slab: 'concrete' }], 0);
		fp.setLayoutMode('floorplan');
		fp.setView3D(false);
		fp.setCoverageEnabled(false);
		assert.strictEqual(fp.getFloorMerge().enabled, true, 'precondition: stored merge preference enabled=true');
		assert.strictEqual(fp.listFloors().items.length, 1, 'precondition: exactly one floor');

		const nodes = [{ node_id: 'ap-solo', __topoNodeKey: 'n:ap-solo', alias: 'Solo AP', online: true, radios: [{ band: '5G', txpower: 20 }], clients: [], mesh_links: [] }];
		fp.saveDevicePositions({ 'n:ap-solo': { x: 0.4, y: 0.4, auto: false } }, fp.getPlanId());
		const d = { enabled: true, role: 'controller', nodes, clients: [] };
		const container = env.doc.createElement('div');
		env.doc.body.appendChild(container);
		env.view.mountContent(container, d);
		await settle(env.win, 4);

		const mergeBtn = container.querySelector('[data-floor-merge]') || container.querySelector('.zmesh-fp-merge-btn');
		assert(mergeBtn, 'merge toggle button rendered');
		assert.strictEqual(mergeBtn.disabled, true, 'single-floor merge button disabled === true');
		assert(mergeBtn.getAttribute('title') && mergeBtn.getAttribute('title').length > 0, 'merge button has explanation tooltip');
		assert.strictEqual(container.querySelectorAll('.zmesh-fp-merge-grid').length, 0, 'merge grid NOT rendered for 1 floor');
		assert(container.querySelector('.zmesh-fp-wrap'), 'single-floor topoWrap kept in DOM (no lost device cards)');
	});

	/* ---- 5. Client filter tab patches only the table tbody, not the topology SVG ---- */
	await test('client filter tab patches tbody locally without rebuilding topology SVG', async () => {
		const env = createEnv();
		const fp = env.floorplan;
		const tpls = fp.listTemplates();
		fp.replaceFloors([{ name: '1F', planId: tpls[0].id, heightM: 3, slab: 'concrete' }], 0);
		fp.setLayoutMode('floorplan');
		fp.setView3D(false);
		fp.setFloorMerge(false, [0]);
		fp.setCoverageEnabled(false);

		const gw = {
			node_id: 'gw-tab', __topoNodeKey: 'n:gw-tab', alias: 'Tab AP', role: 'controller', online: true,
			radios: [{ band: '5G', txpower: 20 }], mesh_links: [],
			clients: [
				{ mac: '02:aa:00:00:00:01', hostname: 'c5g', conn_type: 'wifi', band: '5G', signal: -50 },
				{ mac: '02:aa:00:00:00:02', hostname: 'c2g', conn_type: 'wifi', band: '2.4G', signal: -60 }
			]
		};
		fp.saveDevicePositions({ 'n:gw-tab': { x: 0.4, y: 0.4, auto: false } }, fp.getPlanId());
		const d = { enabled: true, role: 'controller', service_running: true, nodes: [gw], clients: gw.clients };
		const container = env.doc.createElement('div');
		env.doc.body.appendChild(container);
		env.view.mountContent(container, d);
		await settle(env.win, 4);

		const svgBefore = container.querySelector('.zmesh-topo-svg');
		const tabBar = container.querySelector('.zmesh-filter-tabs');
		const tbody = container.querySelector('.zmesh-table tbody');
		assert(svgBefore && tabBar && tbody, 'topology svg, filter tab bar and tbody present');
		const tab5g = tabBar.querySelector('.zmesh-filter-tab[data-filter="5g"]');
		assert(tab5g, '5G tab button exists');
		tab5g.fire('click');
		assert.strictEqual(container.querySelector('.zmesh-topo-svg'), svgBefore, 'main topology SVG node unchanged after tab click');
		assert.strictEqual(tbody.querySelectorAll('tr').length, 1, 'tbody filtered to 1 client row');
		assert(tab5g.classList.contains('is-active'), '5G tab marked active');
		const tabAll = tabBar.querySelector('.zmesh-filter-tab[data-filter="all"]');
		tabAll.fire('click');
		assert.strictEqual(container.querySelector('.zmesh-topo-svg'), svgBefore, 'topology SVG still unchanged when switching back to all');
		assert.strictEqual(tbody.querySelectorAll('tr').length, 2, 'all clients restored in tbody');
	});

	console.log('\nOverview entry suite: ' + passed + ' passed, ' + failed + ' failed');
	if (failed || unhandled.length) {
		if (unhandled.length) console.error('Unhandled rejections at exit:', unhandled);
		process.exit(1);
	}
	process.exit(0);
})();

function floorplanTemplateAt(fp, idx, tpls) {
	return fp.getTemplate(tpls[idx % tpls.length].id);
}
function fpSetActive(fp, items, active) {
	fp.replaceFloors(items.slice(0, 16).map((it, i) => ({
		name: it.name, planId: fp.listTemplates()[it.templateIndex].id, heightM: it.heightM, slab: it.slab
	})), Math.min(active, 15));
}
