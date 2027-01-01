#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Exercise the real LuCI store methods with a private settings directory.
set -eu
HERE="$(cd "$(dirname "$0")" && pwd)"
RPC="${RPC:-$HERE/../root/usr/share/rpcd/ucode/luci.zmesh}"
T="$(mktemp -d)"
trap 'rm -rf "$T"' EXIT
mkdir "$T/settings"

sed -e "s|^import { connect } from 'ubus';|const connect = null;|" \
    -e "s|/etc/zmesh|$T/settings|g" "$RPC" > "$T/luci.zmesh"
LD_LIBRARY_PATH="${UCODE_LIB:-}" "${UCODE:-ucode}" - "$T/luci.zmesh" "$T/settings" <<'UC'
'use strict';
import { readfile } from 'fs';

const methods = loadfile(ARGV[0])()['luci.zmesh'];
const file = ARGV[1] + '/topology_ui.json';
const read = () => methods.get_topology_store.call({}).data;
function save(payload, n) {
	const r = methods.save_topology_store.call({ args: { payload } });
	assert(r.ok && r.keys == n, 'save failed or unexpected key count');
	assert(length(readfile(file)) == r.bytes, 'serialized size');
	assert(readfile(ARGV[1] + '/.topology_ui.json.tmp') == null, 'temporary file left behind');
	return read();
}

const plan = 'zmesh.fp.plan.v1', style = 'zmesh.topo.style.v1';
assert(length(keys(read())) == 0, 'empty initial store');
let data = save({ set: { 'zmesh.fp.plan.v1': 'floor-one' } }, 1);
assert(data[plan] == 'floor-one', 'first floor plan');
data = save({ set: { 'zmesh.topo.style.v1': 'classic' } }, 2);
assert(data[plan] == 'floor-one' && data[style] == 'classic', 'merge persisted values');
data = save({ set: { 'zmesh.fp.plan.v1': 'floor-two' }, remove: [ style ] }, 1);
assert(data[plan] == 'floor-two' && data[style] == null, 'update and remove');
data = save({ replace: { 'zmesh.topo.style.v1': 'modern' } }, 1);
assert(data[plan] == null && data[style] == 'modern', 'replace all');
assert(length(keys(save({ replace: {} }, 0))) == 0, 'clear store');
print('PASS topology store: create, merge, update, remove, replace and clear\n');
UC
