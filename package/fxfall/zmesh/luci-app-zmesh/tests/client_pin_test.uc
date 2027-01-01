// SPDX-License-Identifier: GPL-2.0-only
'use strict';
/*
 * Host ucode unit test for luci.zmesh client_action set_pin (UCI persistence,
 * 2g/5g/6g validation, pin clearing, and immediate zmeshd reload).
 */
import { readfile, writefile, unlink } from 'fs';

const SRC = ARGV[0] || 'luci-app-zmesh/root/usr/share/rpcd/ucode/luci.zmesh';
const self_stat = readfile('/proc/self/stat') || '';
const self_pid = split(self_stat, ' ')[0] || '0';
const rnd = trim(readfile('/proc/sys/kernel/random/uuid') || '');
const TMP = '/tmp/zmesh_client_pin_harness_' + self_pid + '_' + (rnd || ('' + time())) + '.uc';

let code = readfile(SRC);
if (!code) {
	warn(`Cannot read ${SRC}\n`);
	exit(1);
}

code = replace(code, "import { cursor } from 'uci';", 'const cursor = () => global.__uci;');
code = replace(code, "import { connect } from 'ubus';", 'const connect = () => global.__ubus;');
code = replace(code, 'system(', 'global.__sys(');
code = replace(code, "return { 'luci.zmesh': methods };",
	"global.__methods = methods;\nreturn { 'luci.zmesh': methods };");

writefile(TMP, code);

let store = { 'zmesh.global.enabled': '1' };
let commits = 0;
let cmds = [];

global.__sys = (cmd) => {
	push(cmds, cmd);
	return 0;
};
global.__ubus = { call: () => null, list: () => [] };
global.__uci = {
	load: () => true,
	foreach: () => {},
	get: (c, s, o) => store[`${c}.${s}.${o}`] ?? null,
	get_all: (c, s) => (c == 'zmesh' && s == 'global') ? { enabled: '1' } : {},
	set: (c, s, o, v) => {
		if (v == null)
			store[`${c}.${s}.__type`] = o;
		else
			store[`${c}.${s}.${o}`] = v;
	},
	delete: (c, s, o) => {
		delete store[`${c}.${s}.${o}`];
	},
	commit: () => { commits++; }
};

let ok = true;
try {
	loadfile(TMP)();
} catch (e) {
	unlink(TMP);
	die(e);
}
unlink(TMP);

function check(cond, msg) {
	if (!cond) {
		print(`FAIL ${msg}\n`);
		ok = false;
	} else {
		print(`PASS ${msg}\n`);
	}
}

function call_pin(payload) {
	return global.__methods.client_action.call({ args: { payload: payload } });
}

const MAC = '10:09:09:09:09:09';
const SEC = 'client_10_09_09_09_09_09';

// 1. Set node + 5g pin -> persists UCI & triggers zmeshd reload
let r = call_pin({ mac: MAC, action: 'set_pin', target_node_id: '02:02:00:00:00:00', pinned_band: '5g' });
check(r && r.ok === true && r.pinned_node == '02:02:00:00:00:00' && r.pinned_band == '5g',
	'1. set_pin node + 5g returns ok');
check(store[`zmesh.${SEC}.pinned_node`] == '02:02:00:00:00:00' &&
	store[`zmesh.${SEC}.pinned_band`] == '5g' && commits == 1,
	'2. set_pin writes UCI pinned_node/pinned_band and commits');
check(length(cmds) == 1 && cmds[0] == '/etc/init.d/zmeshd reload >/dev/null 2>&1',
	'3. set_pin reloads zmeshd immediately');

// 2. Set 6g band pin -> accepted and reloaded
r = call_pin({ mac: MAC, action: 'set_pin', pinned_node: '', pinned_band: '6G' });
check(r && r.ok === true && r.pinned_node == '' && r.pinned_band == '6g',
	'4. set_pin accepts 6G (normalized to 6g)');
check(store[`zmesh.${SEC}.pinned_node`] == null &&
	store[`zmesh.${SEC}.pinned_band`] == '6g' && length(cmds) == 2,
	'5. set_pin deletes empty pinned_node, saves 6g, and reloads');

// 3. Clear pin -> deletes both options and reloads
r = call_pin({ mac: MAC, action: 'set_pin', target_node_id: '', pinned_band: '' });
check(r && r.ok === true && r.pinned_node == '' && r.pinned_band == '',
	'6. set_pin empty clears binding');
check(store[`zmesh.${SEC}.pinned_node`] == null &&
	store[`zmesh.${SEC}.pinned_band`] == null && length(cmds) == 3,
	'7. set_pin delete removes UCI options and reloads');

// 4. Reject invalid band and invalid node without committing or reloading
const prev_commits = commits;
const prev_cmds = length(cmds);
r = call_pin({ mac: MAC, action: 'set_pin', target_node_id: '', pinned_band: '7g' });
check(r && r.ok === false && commits == prev_commits && length(cmds) == prev_cmds,
	'8. invalid band rejected without commit/reload');
r = call_pin({ mac: MAC, action: 'set_pin', target_node_id: 'bad node!', pinned_band: '5g' });
check(r && r.ok === false && commits == prev_commits && length(cmds) == prev_cmds,
	'9. invalid node_id rejected without commit/reload');

exit(ok ? 0 : 1);
