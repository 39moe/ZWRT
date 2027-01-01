// SPDX-License-Identifier: GPL-2.0-only
'use strict';
/* From luci-app-zmesh: ucode tests/mesh_backhaul_test.uc
 * Drive build_topology_nodes with synthetic iw, UCI and FTTR data. */
import { readfile } from 'fs';

let src = readfile(ARGV[0] || 'root/usr/share/rpcd/ucode/luci.zmesh');
src = replace(src, "import { connect } from 'ubus';", 'const connect = () => global.__bus;');
src = replace(src, "import { cursor } from 'uci';", 'const cursor = () => global.__uci;');
src = replace(src, 'open, popen, readfile, realpath', 'open, realpath');
src = replace(src, 'readfile(', 'global.__read(');
src = replace(src, 'popen(', 'global.__pipe(');
src = replace(src, "return { 'luci.zmesh': methods };", 'return { build_topology_nodes, read_wifi_noise_dbm };');
const rpc = loadstring(src)();
const build = rpc.build_topology_nodes;

global.__read = () => null;
global.__uci = { load: () => true, foreach: () => {}, get: () => null, get_all: () => null };
global.__bus = { list: () => [], call: (obj, op) => obj == 'zte.fttr' && op == 'status' ? global.__fttr : null };
global.__pipe = (cmd) => {
	let data = '';
	if (index(cmd, 'survey dump') >= 0)
		data = global.__survey;
	if (index(cmd, 'station dump') >= 0) {
		global.__dumps++;
		data = global.__stations;
	}
	return { read: () => data, close: () => true };
};
const A = '02:00:00:00:00:aa', B = '02:00:00:00:00:bb', C = '02:00:00:00:00:cc';
const agent = (mac) => ({ al_mac: mac, role: 'agent', online: true, backhaul_port: 'mesh0' });
const peer = (mac, rssi, state) => 'Station ' + mac + ' (on mesh0)\n signal: ' + rssi +
	' dBm\n tx bitrate: 144.4 MBit/s\n mesh plink: ' + state + '\n';
const sa = peer(A, -55, 'ESTAB'), sb = peer(B, -67, 'ESTAB') + ' noise: -95 dBm\n';
function topology(agents, stations, onu) {
	global.__fttr = onu ? { onus: [ onu ] } : null;
	global.__stations = stations;
	global.__dumps = 0;
	const result = build(global.__uci, { role: 'controller' }, { al_mac: '02:00:00:00:00:01' },
		agents, 'disabled', []);
	const nodes = {};
	for (let n in result.nodes)
		nodes[n.node_id] = n;
	return nodes;
}
let fails = 0;
function check(cond, name) {
	print((cond ? 'PASS ' : 'FAIL ') + name + '\n');
	if (!cond)
		fails++;
}
const other = 'Survey data from mesh0\n frequency: 5180 MHz\n noise: -80 dBm\n';
const active = 'Survey data from mesh0\n frequency: 5200 MHz [in use]\n';
/* Production policy: prefer the first valid [in use] survey noise; when no active
 * survey has valid noise, fall back to the first valid noise in [-110, -40] dBm. */
global.__survey = other + active;
check(rpc.read_wifi_noise_dbm('mesh1') == -80, 'fallback to first valid noise when active noise missing');
global.__survey = active;
check(rpc.read_wifi_noise_dbm('mesh_n1') == null, 'missing on-channel noise without any valid noise is unknown');
global.__survey = active + ' noise: -125 dBm\n' + other;
check(rpc.read_wifi_noise_dbm('mesh2') == -80, 'ignore invalid active noise and fallback to valid noise');
global.__survey = active + ' noise: -125 dBm\n';
check(rpc.read_wifi_noise_dbm('mesh_n2') == null, 'only invalid active noise is unknown');
global.__survey = other;
check(rpc.read_wifi_noise_dbm('mesh3') == -80, 'one unmarked channel');
global.__survey = other + 'Survey data from mesh0\n frequency: 5200 MHz\n noise: -81 dBm\n';
check(rpc.read_wifi_noise_dbm('mesh4') == -80, 'multiple unmarked channels use first valid noise');
global.__survey = active + ' noise: -93 dBm\n' + active + ' noise: -92 dBm\n';
check(rpc.read_wifi_noise_dbm('mesh5') == -93, 'ambiguous active survey uses first active valid noise');
global.__survey = other + active + ' noise: -92 dBm\n';
check(rpc.read_wifi_noise_dbm('mesh_n3') == -92, 'active survey noise preferred over other channel');
for (let c in [ [ 'mesh_b110', '-110', -110 ], [ 'mesh_b40', '-40', -40 ], [ 'mesh_b111', '-111', null ], [ 'mesh_b39', '-39', null ] ]) {
	global.__survey = 'Survey data from mesh0\n frequency: 5200 MHz [in use]\n noise: ' + c[1] + ' dBm\n';
	check(rpc.read_wifi_noise_dbm(c[0]) == c[2], 'noise range boundary ' + c[1] + ' -> ' + c[2]);
}
check(rpc.read_wifi_noise_dbm('bad;ifname') == null, 'invalid ifname rejected');
global.__survey = other + active + ' noise: -92 dBm\n';
const empty = (n) => n.link_rssi_dbm == null && n.noise_floor_dbm == null && !length(n.mesh_links);
let a = agent(A), b = agent(B);
for (let dump in [ sa + sb, sb + sa ]) {
	const all = topology([ a, b, agent(C) ], dump);
	check(all[A].link_rssi_dbm == -55 && all[A].mesh_links[0]?.mesh_snr == 37 &&
		all[A].mesh_links[0]?.peer_mac == A && all[A].link_tx_mbps == 144, 'match A with active survey');
	check(all[B].link_rssi_dbm == -67 && all[B].mesh_links[0]?.mesh_snr == 28 &&
		all[B].mesh_links[0]?.peer_mac == B, 'match B with station noise');
	check(empty(all[C]), 'unmatched peer');
	check(global.__dumps == 1, 'one station snapshot');
}
a.backhaul_type = '80211s';
let rows = topology([ a, b ], sa + peer(B, -84, 'LISTEN'));
check(rows[A].link_rssi_dbm == -55 && empty(rows[B]), 'explicit mesh and non-established peer');
check(empty(topology([ a ], sb)[A]), 'unrelated sole peer');
a.link_rssi_dbm = -42;
a.link_tx_mbps = 70;
const reported = topology([ a ], sb)[A];
check(reported.link_rssi_dbm == -42 && reported.link_tx_mbps == 70 && !length(reported.mesh_links),
	'retain reported link values when no peer matches');
a = agent(A);
check(empty(topology([ a ], '')[A]), 'empty station dump');
a.backhaul_type = 'wds';
check(empty(topology([ a ], sa)[A]) && !global.__dumps, 'WDS does not inherit mesh counters');
a.backhaul_type = '80211s';
a.br_mac = B;
check(topology([ a ], sb)[A].link_rssi_dbm == -67, 'bridge address');
check(empty(topology([ a ], sa + sb)[A]), 'ambiguous active links');
a = agent(A);
a.radios = [ { bssid: uc(B), ruid: C } ];
check(topology([ a ], sb)[A].link_rssi_dbm == -67, 'BSSID');
check(topology([ a ], peer(C, -65, 'ESTAB'))[A].link_rssi_dbm == -65, 'radio ID');
rows = topology([ a, b ], sb);
check(empty(rows[A]) && empty(rows[B]), 'ambiguous node identity');
a = agent(A);
a.online = false;
check(empty(topology([ a ], sa)[A]) && !global.__dumps, 'offline');
a.online = true;
a.hops = 2;
check(empty(topology([ a ], sa)[A]) && !global.__dumps, 'second hop');
a.hops = 1;
a.gpon_sn = 'TEST00000001';
let onu = { sn: a.gpon_sn, onu_id: 1, online: true, onu_rx_dbm: -18 };
let n = topology([ a ], sa, onu)[A];
check(n.backhaul_type == 'fttr' && empty(n), 'active FTTR replaces mesh measurements');
onu.online = false;
n = topology([ a ], sa, onu)[A];
check(n.backhaul_type == '80211s' && n.mesh_links[0]?.mesh_snr == 37, 'offline ONU retains live wireless path');
exit(fails ? 1 : 0);
