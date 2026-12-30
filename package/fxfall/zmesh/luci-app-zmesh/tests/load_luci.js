'use strict';
const fs = require('fs');
const path = require('path');

function parsePoString(s) {
	const inner = String(s || '').replace(/^"/, '').replace(/"$/, '');
	return inner.replace(/\\(n|t|r|"|\\)/g, (_, c) =>
		c === 'n' ? '\n' : c === 't' ? '\t' : c === 'r' ? '\r' : c);
}

/* Read the shipped .po catalogue directly instead of duplicating it as a fixture. */
function loadPo(lang) {
	const file = path.join(__dirname, '..', 'po', lang || 'zh_Hans', 'zmesh.po');
	const lines = fs.readFileSync(file, 'utf8').split(/\r?\n/);
	const out = {};
	let msgid = null, msgstr = null, field = null;
	function flush() {
		if (msgid !== null && msgstr !== null)
			out[msgid] = msgstr;
		msgid = null;
		msgstr = null;
	}
	for (const raw of lines) {
		const line = raw.trim();
		if (!line || line[0] === '#')
			continue;
		if (line.startsWith('msgid ')) {
			flush();
			field = 'id';
			msgid = parsePoString(line.slice(6));
		} else if (line.startsWith('msgstr ')) {
			field = 'str';
			msgstr = parsePoString(line.slice(7));
		} else if (line[0] === '"') {
			const piece = parsePoString(line);
			if (field === 'id' && msgid !== null)
				msgid += piece;
			else if (field === 'str' && msgstr !== null)
				msgstr += piece;
		} else {
			flush();
			field = null;
		}
	}
	flush();
	return out;
}

function loadModule(path, extra) {
	const code = fs.readFileSync(path, 'utf8');
	const baseclass = { extend: (o) => o };
	const mem = {};
	const win = global.window || {
		localStorage: {
			getItem: (k) => (k in mem ? mem[k] : null),
			setItem: (k, v) => { mem[k] = String(v); },
			removeItem: (k) => { delete mem[k]; }
		}
	};
	const args = {
		baseclass,
		_: (s) => s,
		window: win,
		document: global.document || undefined,
		L: {},
		rpc: {},
		ui: {}
	};
	Object.assign(args, extra || {});
	return new Function('baseclass', '_', 'window', 'document', 'L', 'rpc', 'ui', 'signal_ie', 'floorplan', code)(
		args.baseclass, args._, args.window, args.document, args.L, args.rpc, args.ui,
		args.signal_ie, args.floorplan);
}

module.exports = { loadModule, loadPo };
