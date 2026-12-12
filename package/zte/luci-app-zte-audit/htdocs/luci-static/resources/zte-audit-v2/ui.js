'use strict';
'require baseclass';
'require dom';
'require zte-audit-v2.format as fmt';

/*
 * Small self-designed component library for the audit page.
 * All class names use the "zaudit-" prefix and all styling lives in
 * zte-audit/zte-audit.css, loaded once per document.
 */

/*
 * SINK HARDENING (stored XSS): LuCI's DOM.append() assigns a plain string
 * child through node.innerHTML (= HTML parsing). Backend controlled values
 * (hostname, domain/SNI, alias, app/group names, error text, ...) must never
 * take that path. Every module of this package therefore aliases the global
 * safeE() to aui.el; aui.el converts children to document.createTextNode() and
 * drops null/undefined entries (LuCI would otherwise render the literal
 * "null" for null items inside a children array).
 */
var RAW_E = E;
var RAW_TEXT = null;

function isDomNode(v) {
	/* Text/Comment/Element all carry nodeType; Text nodes have no tagName, so
	 * a tagName-only check would re-wrap them and render "[object Text]". */
	return !!(v && typeof v === 'object' && (
		typeof v.nodeType === 'number' ||
		typeof v.nodeName === 'string' ||
		typeof v.tagName === 'string' ||
		(typeof Node !== 'undefined' && v instanceof Node)
	));
}

function domText(v) {
	var value = (v === null || v === undefined) ? '' : String(v);
	if (RAW_TEXT == null) {
		if (typeof document !== 'undefined' && typeof document.createTextNode === 'function')
			return document.createTextNode(value);
		return value;
	}
	return RAW_TEXT(value);
}

/* Convert any value into a safe DOM child: DOM nodes stay unchanged, arrays
 * are flattened, null/undefined/false are dropped, everything else becomes
 * a text node. */
function normalizeChild(v, out) {
	if (v === null || v === undefined || v === false)
		return;
	if (Array.isArray(v)) {
		for (var i = 0; i < v.length; i++)
			normalizeChild(v[i], out);
		return;
	}
	if (typeof v === 'function') {
		out.push(v);
		return;
	}
	out.push(isDomNode(v) ? v : domText(v));
}

function content(children) {
	var out = [];
	normalizeChild(children, out);
	return out;
}

function safeE(tag, attrs, children) {
	/* safeE(array) fragment form */
	if (Array.isArray(tag))
		return RAW_E.apply(null, arguments);

	/* safeE(tag) / safeE(tag, attrs) forms */
	if (arguments.length < 3)
		return RAW_E.apply(null, arguments);

	/* safeE(tag, null, children): keep children, ignore the null attrs slot. */
	if (attrs === null || attrs === undefined)
		return RAW_E(tag, {}, content(children));

	/* safeE(tag, children) two-argument form */
	if (typeof attrs !== 'object' || Array.isArray(attrs) || isDomNode(attrs))
		return RAW_E(tag, content(attrs));

	return RAW_E(tag, attrs, content(children));
}

var CSS_ID = 'zaudit-stylesheet-v1';
var CSS_HREF = null;

function resourceUrl(path) {
	if (typeof L !== 'undefined' && L && typeof L.resource === 'function')
		return L.resource(path);
	return '/luci-static/resources/' + path;
}

function ensureCss() {
	if (CSS_HREF == null)
		CSS_HREF = resourceUrl('zte-audit-v2/zte-audit.css') + '?v=0.1.0';
	if (typeof document === 'undefined' || !document.head || !document.createElement)
		return;
	if (document.getElementById && document.getElementById(CSS_ID))
		return;
	var link = document.createElement('link');
	link.id = CSS_ID;
	link.rel = 'stylesheet';
	link.href = CSS_HREF;
	document.head.appendChild(link);
}

function cls(base, extra) {
	return extra ? (base + ' ' + extra) : base;
}

function pill(tone, text, title) {
	var attrs = { 'class': 'zaudit-pill is-' + (tone || 'neutral') };
	if (title)
		attrs.title = title;
	return safeE('span', attrs, text == null ? '' : String(text));
}

function tag(tone, text, title) {
	var attrs = { 'class': 'zaudit-tag is-' + (tone || 'neutral') };
	if (title)
		attrs.title = title;
	return safeE('span', attrs, text == null ? '' : String(text));
}

function button(label, opts) {
	opts = opts || {};
	var klass = 'cbi-button';
	if (opts.kind === 'primary')
		klass += ' cbi-button-action';
	else if (opts.kind === 'danger')
		klass += ' cbi-button-negative';
	else if (opts.kind === 'ok')
		klass += ' cbi-button-positive';
	klass += ' zaudit-btn';
	if (opts.small)
		klass += ' zaudit-btn-sm';
	var attrs = {
		'type': 'button',
		'class': klass,
		'click': opts.click || function() {}
	};
	if (opts.disabled)
		attrs.disabled = true;
	if (opts.title)
		attrs.title = opts.title;
	return safeE('button', attrs, label);
}

function card(children, extraClass) {
	return safeE('div', { 'class': cls('zaudit-card', extraClass) }, children);
}

function kpi(label, value, foot, tone) {
	return safeE('div', { 'class': 'zaudit-kpi' + (tone ? ' is-' + tone : '') }, [
		safeE('div', { 'class': 'zaudit-kpi-lbl' }, label),
		safeE('div', { 'class': 'zaudit-kpi-val' }, value),
		foot ? safeE('div', { 'class': 'zaudit-kpi-foot' }, foot) : null
	]);
}

function sectionHeader(title, extra) {
	return safeE('div', { 'class': 'zaudit-sec-hd' }, [
		safeE('div', { 'class': 'zaudit-sec-title' }, title),
		extra ? safeE('div', { 'class': 'zaudit-sec-extra' }, extra) : null
	]);
}

function callout(tone, title, children, actions) {
	var body = [];
	if (title)
		body.push(safeE('div', { 'class': 'zaudit-callout-title' }, title));
	if (children)
		body.push(safeE('div', { 'class': 'zaudit-callout-body' }, children));
	if (actions && actions.length)
		body.push(safeE('div', { 'class': 'zaudit-callout-actions' }, actions));
	return safeE('div', { 'class': 'zaudit-callout is-' + (tone || 'info') }, body);
}

function bar(pct, tone) {
	var p = Math.max(0, Math.min(100, Number(pct) || 0));
	return safeE('div', { 'class': 'zaudit-bar' }, [
		safeE('div', {
			'class': 'zaudit-bar-fill is-' + (tone || 'info'),
			'style': 'width:' + p.toFixed(1) + '%;'
		})
	]);
}

function progress(pct, tone, label) {
	var p = Math.max(0, Math.min(100, Number(pct) || 0));
	var children = [
		safeE('div', { 'class': 'zaudit-progress-track' }, [
			safeE('div', {
				'class': 'zaudit-progress-fill is-' + (tone || 'ok'),
				'style': 'width:' + p.toFixed(1) + '%;'
			})
		])
	];
	if (label)
		children.push(safeE('div', { 'class': 'zaudit-progress-lbl zaudit-num' }, label));
	return safeE('div', { 'class': 'zaudit-progress' }, children);
}

/* Rank list row: name + count + proportional bar, optionally clickable. */
function rankRow(name, count, max, opts) {
	opts = opts || {};
	var pct = (Number(max) > 0) ? (Number(count) * 100 / Number(max)) : 0;
	var attrs = {
		'class': 'zaudit-rank' + (opts.onClick ? ' is-clickable' : ''),
		'title': opts.title || ''
	};
	if (opts.onClick) {
		attrs.click = opts.onClick;
		attrs.role = 'button';
		attrs.tabindex = '0';
		attrs.keydown = function(ev) {
			if (ev && (ev.key === 'Enter' || ev.key === ' ')) {
				ev.preventDefault();
				opts.onClick(ev);
			}
		};
	}
	return safeE('div', attrs, [
		safeE('div', { 'class': 'zaudit-rank-top' }, [
			safeE('div', { 'class': 'zaudit-rank-name-block' }, [
				opts.prefix || null,
				safeE('span', { 'class': 'zaudit-rank-name' }, name == null || name === '' ? fmt.T('zte-audit.common.none') : String(name)),
				opts.meta ? safeE('span', { 'class': 'zaudit-rank-meta' }, opts.meta) : null
			]),
			safeE('span', { 'class': 'zaudit-rank-val zaudit-num' }, opts.valueText || fmt.fmtInt(count))
		]),
		bar(pct, opts.tone || 'info')
	]);
}

function state(kind, title, hint, actions) {
	var icon = { loading: '…', empty: '∅', error: '!', info: 'i' }[kind] || 'i';
	return safeE('div', { 'class': 'zaudit-state is-' + kind }, [
		safeE('div', { 'class': 'zaudit-state-icon', 'aria-hidden': 'true' }, icon),
		safeE('div', { 'class': 'zaudit-state-title' }, title || ''),
		hint ? safeE('div', { 'class': 'zaudit-state-hint' }, hint) : null,
		(actions && actions.length) ? safeE('div', { 'class': 'zaudit-state-actions' }, actions) : null
	]);
}

function loading(text) {
	return state('loading', text || fmt.T('zte-audit.common.loading'), null, null);
}

function errorText(err) {
	if (!err)
		return fmt.T('zte-audit.common.unknown');
	if (typeof err === 'string')
		return err;
	if (err.message)
		return String(err.message);
	return String(err);
}

function errorBox(title, err, onRetry) {
	var actions = onRetry ? [button(fmt.T('zte-audit.common.retry'), { click: onRetry })] : null;
	return state('error', title || fmt.T('zte-audit.logs.failed'), errorText(err), actions);
}

function field(label, control, hint) {
	return safeE('label', { 'class': 'zaudit-field' }, [
		safeE('span', { 'class': 'zaudit-field-lbl' }, label),
		control,
		hint ? safeE('span', { 'class': 'zaudit-field-hint' }, hint) : null
	]);
}

function input(opts) {
	opts = opts || {};
	var attrs = {
		'type': opts.type || 'text',
		'class': 'zaudit-input',
		'value': (opts.value == null) ? '' : String(opts.value)
	};
	if (opts.placeholder)
		attrs.placeholder = opts.placeholder;
	if (opts.onInput)
		attrs.input = opts.onInput;
	if (opts.onChange)
		attrs.change = opts.onChange;
	if (opts.onFocus)
		attrs.focus = opts.onFocus;
	if (opts.onBlur)
		attrs.blur = opts.onBlur;
	if (opts.disabled)
		attrs.disabled = true;
	if (opts.title)
		attrs.title = opts.title;
	if (opts.ariaLabel)
		attrs['aria-label'] = opts.ariaLabel;
	return safeE('input', attrs);
}

/* options: [{ value, label, selected }] */
function select(opts) {
	opts = opts || {};
	var attrs = { 'class': 'zaudit-select' };
	if (opts.onChange)
		attrs.change = opts.onChange;
	if (opts.disabled)
		attrs.disabled = true;
	if (opts.title)
		attrs.title = opts.title;
	if (opts.ariaLabel)
		attrs['aria-label'] = opts.ariaLabel;
	var children = (opts.options || []).map(function(o) {
		var oa = { 'value': String(o.value) };
		if (o.selected)
			oa.selected = '';
		if (o.disabled)
			oa.disabled = true;
		return safeE('option', oa, o.label);
	});
	return safeE('select', attrs, children);
}

/* Native checkbox + custom switch track. */
function toggleRow(label, desc, checked, disabled, onChange, extraNote) {
	var cb = safeE('input', {
		'type': 'checkbox',
		'class': 'zaudit-switch-input',
		'change': function(ev) {
			if (onChange)
				onChange(!!(ev && ev.target && ev.target.checked));
		}
	});
	cb.checked = !!checked;
	cb.disabled = !!disabled;
	var text = [
		safeE('span', { 'class': 'zaudit-toggle-lbl' }, label),
		desc ? safeE('span', { 'class': 'zaudit-toggle-desc' }, desc) : null
	];
	if (extraNote)
		text.push(safeE('span', { 'class': 'zaudit-toggle-note' }, extraNote));
	return safeE('div', { 'class': 'zaudit-toggle' + (disabled ? ' is-disabled' : '') }, [
		safeE('label', { 'class': 'zaudit-switch' }, [cb, safeE('span', { 'class': 'zaudit-switch-track', 'aria-hidden': 'true' })]),
		safeE('div', { 'class': 'zaudit-toggle-text' }, text)
	]);
}

function downloadBlob(blob, filename) {
	if (typeof document === 'undefined')
		return false;
	var url = (typeof URL !== 'undefined' && URL.createObjectURL) ? URL.createObjectURL(blob) : null;
	var a = safeE('a', { 'href': url || '#', 'download': filename || 'download.bin' });
	if (document.body) {
		document.body.appendChild(a);
		a.click();
		document.body.removeChild(a);
	}
	if (url && URL.revokeObjectURL)
		setTimeout(function() { URL.revokeObjectURL(url); }, 1000);
	return true;
}

function debounce(fn, wait) {
	var timer = null;
	function wrapped() {
		var args = arguments, self = this;
		if (timer != null)
			clearTimeout(timer);
		timer = setTimeout(function() {
			timer = null;
			fn.apply(self, args);
		}, wait || 300);
	}
	wrapped.cancel = function() {
		if (timer != null) {
			clearTimeout(timer);
			timer = null;
		}
	};
	return wrapped;
}

function kv(label, value) {
	return safeE('div', { 'class': 'zaudit-kv' }, [
		safeE('span', { 'class': 'zaudit-kv-lbl' }, label),
		safeE('span', { 'class': 'zaudit-kv-val' }, value)
	]);
}

return baseclass.extend({
	el: safeE,
	text: domText,
	content: content,
	ensureCss: ensureCss,
	pill: pill,
	tag: tag,
	button: button,
	card: card,
	kpi: kpi,
	sectionHeader: sectionHeader,
	callout: callout,
	bar: bar,
	progress: progress,
	rankRow: rankRow,
	state: state,
	loading: loading,
	errorText: errorText,
	errorBox: errorBox,
	field: field,
	input: input,
	select: select,
	toggleRow: toggleRow,
	downloadBlob: downloadBlob,
	debounce: debounce,
	kv: kv
});
