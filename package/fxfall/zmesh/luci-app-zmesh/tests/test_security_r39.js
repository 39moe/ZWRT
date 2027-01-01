'use strict';
/* Offline regression suite for the r39 front-end security hardening:
 *  - no dynamic bare-string E() children (LuCI dom.append innerHTML sink)
 *  - UI text / MAC / error-message sanitisation
 *  - floorplan group / room name sanitisation and localStorage key whitelist
 *  - shared SVG node attribute & href whitelist
 */
const assert = require('assert');
const fs = require('fs');
const path = require('path');

const ROOT = path.join(__dirname, '..');
const RES = path.join(ROOT, 'htdocs', 'luci-static', 'resources');
const mem = {};
const win = {
	localStorage: {
		getItem: (k) => (k in mem ? mem[k] : null),
		setItem: (k, v) => { mem[k] = String(v); },
		removeItem: (k) => { delete mem[k]; }
	}
};
const floorplanSrc = fs.readFileSync(path.join(RES, 'zmesh/floorplan.js'), 'utf8');
const floorplan = new Function('baseclass', '_', 'window', 'document', 'L', 'rpc', 'ui', 'floorplan', floorplanSrc)(
	{ extend: (o) => o }, (s) => s, win, undefined, {}, {}, {}, undefined);

const apiSrc = fs.readFileSync(path.join(RES, 'zmesh/api.js'), 'utf8');
const api = new Function('baseclass', 'form', 'rpc', 'uci', 'ui', 'L', 'window', 'floorplan', 'document', apiSrc)(
	{ extend: (o) => o }, {}, { declare: () => () => Promise.resolve({}) }, {}, {},
	{ resource: (a, b) => '/' + [a, b].filter(Boolean).join('/'), url: () => '/' }, win, floorplan, undefined);

let passed = 0, failed = 0;
function test(name, fn) {
	try { fn(); console.log('PASS ' + name); passed++; }
	catch (e) { console.error('FAIL ' + name + ' - ' + e.message); failed++; }
}

/* Parse E(tag, attrs, children) calls and return the raw third argument. */
function splitArgs(s) {
	const args = [];
	let depth = 0, q = null, esc = false, start = 0;
	for (let i = 0; i < s.length; i++) {
		const ch = s[i];
		if (q) {
			if (esc) esc = false;
			else if (ch === '\\') esc = true;
			else if (ch === q) q = null;
			continue;
		}
		if (ch === '\'' || ch === '"' || ch === '`') { q = ch; continue; }
		if (ch === '(' || ch === '[' || ch === '{') depth++;
		else if (ch === ')' || ch === ']' || ch === '}') {
			if (depth === 0) { args.push(s.slice(start, i).trim()); return args; }
			depth--;
		}
		else if (ch === ',' && depth === 0) { args.push(s.slice(start, i).trim()); start = i + 1; }
	}
	return args;
}

test('production JS has no dynamic bare-string E() children (innerHTML sink)', () => {
	const files = [];
	(function walk(d) {
		for (const ent of fs.readdirSync(d, { withFileTypes: true })) {
			const p = path.join(d, ent.name);
			if (ent.isDirectory()) walk(p);
			else if (ent.name.endsWith('.js')) files.push(p);
		}
	})(RES);
	const clean = /^(?:\[|E\(|[A-Za-z_$][\w$.]*\.(?:map|concat)\(|preJson\(|txt\(|ui\.|api\.|L\.|document\.|\$|function|\{)/;
	const literal = /^(?:_\(\s*'(?:[^'\\]|\\.)*'\s*\)|'(?:[^'\\]|\\.)*'|"(?:[^"\\]|\\.)*"|[0-9]+)$/;
	const arrayVar = /^(?:bhChNodes|endInput|dayBoxes|rows|onlineClientOpts|statusPills|vendorRows|halRows|quickCtrlRow|hostCell|blocks|card|radioBlocks|badges|wishLines|actions|cards|preProvCards|enChk|bandSel|sIn|eSel|kIn|isoChk|delBtn|acts|en|ch|bw|tp|actionGroup|topoSub|legendItems|profBadges|grpSel|timerHost|aclTagsHost|diagHost|saveModalBtn|okBtn|closeBtn|toggleBtn|traceBlock|ftPill|kvPill|fileMetaEl|addTimerBtn|saveBtn|bhChSel|onlinePicker|yes|no|unknown|label|kCell|showBssPwd|statusPills)$/;
	const offenders = [];
	for (const f of files) {
		const src = fs.readFileSync(f, 'utf8');
		const re = /\bE\s*\(/g;
		let m;
		while ((m = re.exec(src))) {
			const args = splitArgs(src.slice(m.index + m[0].length));
			if (args.length < 3) continue;
			const third = args[2];
			if (clean.test(third) || literal.test(third) || arrayVar.test(third)) continue;
			/* Ternaries returning a DOM node or an empty string are safe
			 * (dom.append(elem) uses appendChild, '' sets innerHTML=''). */
			if (/E\(/.test(third) || /badge\(/.test(third) || /\.concat\(/.test(third) || /^profBadges\.length \?/.test(third)) continue;
			offenders.push(path.basename(f) + ':' + (src.slice(0, m.index).split('\n').length) + ' ' + third.slice(0, 70));
		}
	}
	assert.deepStrictEqual(offenders, [], 'bare-string children found: ' + offenders.join(' | '));
});

test('cleanUiText strips control, bidi and zero-width characters', () => {
	assert.strictEqual(api.cleanUiText('<img src=x onerror=1>', 40), '<img src=x onerror=1>');
	assert.strictEqual(api.cleanUiText('主卧\u202e\u200b\u2066.exe', 40), '主卧.exe');
	assert.strictEqual(api.cleanUiText('  A\u0000B\u007fC  ', 40), 'ABC');
	assert.strictEqual(api.cleanUiText('1234567890', 5), '12345');
});

test('safeMac enforces strict MAC format', () => {
	assert.strictEqual(api.safeMac('AA:BB:CC:DD:EE:FF'), 'aa:bb:cc:dd:ee:ff');
	assert.strictEqual(api.safeMac('<svg/onload=alert(1)>'), '');
	assert.strictEqual(api.safeMac('aa:bb:cc:dd:ee'), '');
});

test('safeErrorText suppresses daemon paths and stack traces', () => {
	const generic = api.safeErrorText({ message: "sh: /etc/zmesh/foo: Permission denied" }, '保存失败');
	assert.strictEqual(generic, '保存失败');
	assert.strictEqual(api.safeErrorText({ message: 'at Object.<anonymous> (/www/luci.js:12:3)' }, '操作失败'), '操作失败');
	assert.strictEqual(api.safeErrorText({ message: '<img src=x onerror=1>' }, '操作失败'), '<img src=x onerror=1>');
	assert.strictEqual(api.safeErrorText(null, '操作失败'), '操作失败');
	assert.strictEqual(api.safeErrorText({ message: '拓扑图数据超过存储上限' }, '操作失败'), '拓扑图数据超过存储上限');
	assert.strictEqual(api.safeErrorText('sh: cannot open /var/run/zmesh/zmeshd.sock', '操作失败'), '操作失败', '/var/ path suppressed');
	assert.strictEqual(api.safeErrorText({ message: 'failed to read /root/.ssh/id_rsa' }, '操作失败'), '操作失败', '/root/ path suppressed');
	assert.strictEqual(api.safeErrorText({ message: 'open /run/zmesh.sock: No such file' }, '操作失败'), '操作失败', '/run/ path suppressed');
});

test('ensureI18n rejects traversal/invalid language codes via strict whitelist', () => {
	function runEnsure(lang) {
		const srcs = [];
		const mockDoc = {
			createElement() {
				const s = { onload: null, onerror: null };
				Object.defineProperty(s, 'src', { set(v) { this._src = v; }, get() { return this._src; } });
				return s;
			},
			head: { appendChild(s) { srcs.push(s.src); if (s.onload) s.onload(); } },
			querySelectorAll() { return []; }
		};
		const L = {
			env: { lang: lang },
			url: function() { return '/cgi-bin/luci/' + Array.prototype.join.call(arguments, '/'); },
			resource: function() { return '/res'; }
		};
		const mod = new Function('baseclass', 'form', 'rpc', 'uci', 'ui', 'L', 'window', 'floorplan', 'document', '_', apiSrc)(
			{ extend: (o) => o }, {}, { declare: () => () => Promise.resolve({}) }, {}, {}, L, win, floorplan, mockDoc, (s) => s);
		mod.ensureI18n();
		return srcs;
	}
	const bad1 = runEnsure('../../admin/ubus');
	const bad2 = runEnsure('zh<script>');
	const bad3 = runEnsure('zh_cn');
	assert.deepStrictEqual(bad1, [], 'traversal lang falls back to en (no script)');
	assert.deepStrictEqual(bad2, [], 'markup lang falls back to en (no script)');
	assert.deepStrictEqual(bad3, [], 'underscore lang outside whitelist falls back to en');
	const ok = runEnsure('zh-Hans');
	assert.strictEqual(ok.length, 1, 'valid hyphenated lang loads once');
	assert(ok[0].indexOf('/cgi-bin/luci/admin/translations/zh-Hans?') === 0, 'safe translation URL: ' + ok[0]);
});

test('floorplan group sanitisation rejects malicious id and oversized name', () => {
	floorplan.storeSet('zmesh.fp.groups.v1', JSON.stringify({
		default: [
			{ id: '<img src=x onerror=alert(1)>', name: 'evil', members: ['aa:bb:cc:dd:ee:01', 'aa:bb:cc:dd:ee:02'] },
			{ id: 'g_ok', name: '主卧\u202e\u200b设备 ' + 'X'.repeat(80), members: ['aa:bb:cc:dd:ee:01', 'aa:bb:cc:dd:ee:02'] }
		]
	}));
	const groups = api.getFloorplanGroups('default');
	assert.strictEqual(groups.length, 1);
	assert.strictEqual(groups[0].id, 'g_ok');
	assert.strictEqual(groups[0].name.length <= 40, true);
	assert(groups[0].name.includes('主卧设备'));
});

test('normalizeRoom strips bidi overrides and constrains id/kind', () => {
	const r = floorplan.normalizeRoom({
		id: '<img src=x onerror=1>', name: '客厅\u202e\u200b', kind: 'living<script>'
	}, 0);
	assert(/^[A-Za-z0-9_.:-]+$/.test(r.id), 'safe room id: ' + r.id);
	assert.strictEqual(r.name, '客厅');
	assert.strictEqual(r.kind, 'livingscript');
});

test('safeSvgNode rejects on* attributes and unsafe hrefs', () => {
	const doc = {
		createElementNS(ns, tag) {
			return {
				tag, attrs: {}, children: [],
				setAttribute(k, v) { this.attrs[k] = String(v); },
				appendChild(c) { this.children.push(c); return c; }
			};
		},
		createTextNode(t) { return { text: String(t) }; }
	};
	const el = floorplan.safeSvgNode('image', {
		'id': 'img1',
		'onload': 'alert(1)',
		'href': 'javascript:alert(1)',
		'xlink:href': 'data:image/svg+xml;base64,PHN2Zz4='
	}, ['text'], doc);
	assert(el);
	assert.strictEqual(el.attrs.id, 'img1');
	assert.strictEqual(el.attrs.onload, undefined, 'onload dropped');
	assert.strictEqual(el.attrs.href, undefined, 'javascript href dropped');
	assert.strictEqual(el.attrs['xlink:href'], undefined, 'svg data URL dropped');
	assert.strictEqual(el.children.length, 1);
	assert.strictEqual(el.children[0].text, 'text');
	const ok = floorplan.safeSvgNode('image', {
		'href': 'data:image/png;base64,QUJD',
		'xlink:href': '/luci-static/resources/zmesh/router.svg'
	}, [], doc);
	assert.strictEqual(ok.attrs.href, 'data:image/png;base64,QUJD');
	assert.strictEqual(ok.attrs['xlink:href'], '/luci-static/resources/zmesh/router.svg');
	const jpegOk = floorplan.safeSvgNode('image', {
		'href': 'data:image/jpeg;base64,/9j/4AAQ',
		'xlink:href': 'data:image/webp;base64,UklGR'
	}, [], doc);
	assert.strictEqual(jpegOk.attrs.href, 'data:image/jpeg;base64,/9j/4AAQ', 'custom floorplan JPEG data URL allowed');
	assert.strictEqual(jpegOk.attrs['xlink:href'], 'data:image/webp;base64,UklGR', 'WebP data URL allowed');
	assert.strictEqual(floorplan.safeSvgHref('//evil.example/x.png'), '', 'protocol-relative href rejected');
	assert.strictEqual(floorplan.safeSvgNode('<script', {}, [], doc), null, 'invalid tag rejected');
});

test('storeSet / storeRemove allow only topology UI keys', () => {
	floorplan.setPersistHandler((obj) => obj);
	assert.strictEqual(floorplan.storeSet('zmesh.password', 'secret'), false);
	assert.strictEqual(floorplan.storeSet('zmesh.fp.token', 'abc'), false);
	assert.strictEqual(floorplan.storeSet('zmesh.fp.plan.v1', 'twobed'), true);
	assert.strictEqual(floorplan.storeGet('zmesh.fp.plan.v1'), 'twobed');
	const keys = Object.keys(mem).filter((k) => k.startsWith('zmesh.'));
	assert(keys.every((k) => !/(?:password|passwd|secret|token|private[_-]?key)/i.test(k)), 'no credential-like keys');
});

console.log('\nSecurity regression suite (r39):', passed, 'passed,', failed, 'failed');
process.exit(failed ? 1 : 0);
