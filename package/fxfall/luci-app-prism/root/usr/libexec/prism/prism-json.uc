#!/usr/bin/ucode
// SPDX-License-Identifier: MIT
// Prism sing-box (v1.12 - v1.14+) runtime config.json synthesizer.

import * as fs from 'fs';

function trim_str(s) {
	if (type(s) != 'string')
		return '';
	return replace(replace(s, /^[ \t\r\n]+/, ''), /[ \t\r\n]+$/, '');
}

function split_lines(s) {
	let out = [];
	if (type(s) != 'string' || s == '')
		return out;
	for (let line in split(s, /\r?\n/)) {
		let t = trim_str(line);
		if (t != '')
			push(out, t);
	}
	return out;
}

function is_ipv4_literal(host) {
	if (type(host) != 'string')
		return false;
	let m = match(host, /^([0-9]+)\.([0-9]+)\.([0-9]+)\.([0-9]+)$/);
	if (!m)
		return false;
	for (let i = 1; i <= 4; i++) {
		let v = int(m[i]);
		if (v < 0 || v > 255)
			return false;
	}
	return true;
}

function is_ipv6_literal(host) {
	if (type(host) != 'string' || index(host, ':') < 0)
		return false;
	return match(host, /^[0-9A-Fa-f:.]+$/) != null;
}

function is_ip_literal(host) {
	return is_ipv4_literal(host) || is_ipv6_literal(host);
}

function parse_ipv4_u32(host) {
	if (!is_ipv4_literal(host))
		return -1;
	let m = split(host, '.');
	return (((int(m[0]) * 256) + int(m[1])) * 256 + int(m[2])) * 256 + int(m[3]);
}

function mask_ipv4_u32(ipn, plen) {
	if (plen <= 0)
		return 0;
	if (plen >= 32)
		return ipn;
	let step = 1 << (32 - plen);
	return int(ipn / step) * step;
}

function parse_ipv4_cidr(s, min_bits, max_bits) {
	if (type(s) != 'string')
		return null;
	let p = split(trim_str(s), '/');
	if (length(p) != 2 || !match(p[1], /^[0-9]+$/))
		return null;
	let ipn = parse_ipv4_u32(p[0]);
	let bits = int(p[1]);
	if (ipn < 0 || bits < min_bits || bits > max_bits)
		return null;
	return { raw: p[0] + '/' + bits, ipn: ipn, bits: bits };
}

function ipv4_cidr_overlaps(c1, c2) {
	let a = parse_ipv4_cidr(c1, 1, 32);
	let b = parse_ipv4_cidr(c2, 1, 32);
	if (!a || !b)
		return false;
	let m = (a.bits < b.bits) ? a.bits : b.bits;
	return mask_ipv4_u32(a.ipn, m) == mask_ipv4_u32(b.ipn, m);
}

function parse_hex16(s) {
	if (type(s) != 'string' || s == '' || length(s) > 4 || !match(s, /^[0-9A-Fa-f]+$/))
		return -1;
	return int(s, 16);
}

function parse_ipv6_words(ip) {
	if (type(ip) != 'string' || ip == '' || index(ip, ':::') >= 0)
		return null;
	if (match(ip, /^:[^:]/) || match(ip, /[^:]:$/))
		return null;
	let words = [ 0, 0, 0, 0, 0, 0, 0, 0 ];
	let dc = index(ip, '::');
	if (dc >= 0) {
		let left = substr(ip, 0, dc);
		let right = substr(ip, dc + 2);
		if (index(right, '::') >= 0)
			return null;
		let la = (left == '') ? [] : split(left, ':');
		let ra = (right == '') ? [] : split(right, ':');
		if (length(la) + length(ra) > 7)
			return null;
		let pos = 0;
		for (let seg in la) {
			let v = parse_hex16(seg);
			if (v < 0)
				return null;
			words[pos++] = v;
		}
		pos += 8 - (length(la) + length(ra));
		for (let seg in ra) {
			let v = parse_hex16(seg);
			if (v < 0)
				return null;
			words[pos++] = v;
		}
	} else {
		let la = split(ip, ':');
		if (length(la) != 8)
			return null;
		for (let i = 0; i < 8; i++) {
			let v = parse_hex16(la[i]);
			if (v < 0)
				return null;
			words[i] = v;
		}
	}
	return words;
}

function parse_ipv6_cidr(s, min_bits, max_bits) {
	if (type(s) != 'string')
		return null;
	let p = split(trim_str(s), '/');
	if (length(p) != 2 || !match(p[1], /^[0-9]+$/))
		return null;
	let w = parse_ipv6_words(p[0]);
	let bits = int(p[1]);
	if (!w || bits < min_bits || bits > max_bits)
		return null;
	return { raw: p[0] + '/' + bits, words: w, bits: bits };
}

function ipv6_cidr_overlaps(c1, c2) {
	let a = parse_ipv6_cidr(c1, 1, 128);
	let b = parse_ipv6_cidr(c2, 1, 128);
	if (!a || !b)
		return false;
	let m = (a.bits < b.bits) ? a.bits : b.bits;
	for (let i = 0; i < 8; i++) {
		if (i * 16 >= m)
			return true;
		if ((i + 1) * 16 <= m) {
			if (a.words[i] != b.words[i])
				return false;
		} else {
			let shift = 16 - (m - i * 16);
			if ((a.words[i] >> shift) != (b.words[i] >> shift))
				return false;
		}
	}
	return true;
}

function select_safe_tun_addr4(preferred, fake_cidr) {
	let cands = [
		'172.19.0.1/30',
		'172.31.255.253/30',
		'10.255.255.253/30',
		'192.168.255.253/30',
		'100.127.255.253/30',
		'172.29.255.253/30'
	];
	let pref = parse_ipv4_cidr(preferred, 8, 30);
	if (pref && !ipv4_cidr_overlaps(pref.raw, fake_cidr))
		return pref.raw;
	for (let c in cands) {
		if (!ipv4_cidr_overlaps(c, fake_cidr))
			return c;
	}
	return '172.19.0.1/30';
}

function select_safe_tun_addr6(preferred, fake_cidr) {
	let cands = [
		'fdfe:dcba:9876::1/126',
		'fdff:7072:6973:6d00::1/126',
		'fd70:7269:736d::1/126',
		'fcff:7072:6973:6d00::1/126'
	];
	let pref = parse_ipv6_cidr(preferred, 8, 126);
	if (pref && !ipv6_cidr_overlaps(pref.raw, fake_cidr))
		return pref.raw;
	for (let c in cands) {
		if (!ipv6_cidr_overlaps(c, fake_cidr))
			return c;
	}
	return 'fdfe:dcba:9876::1/126';
}

function parse_host_port(addr, default_port) {
	let host = addr;
	let port = default_port;
	if (substr(addr, 0, 1) == '[') {
		let close_idx = index(addr, ']');
		if (close_idx > 1) {
			host = substr(addr, 1, close_idx - 1);
			let rest = substr(addr, close_idx + 1);
			if (substr(rest, 0, 1) == ':') {
				let p = int(substr(rest, 1));
				if (p > 0 && p <= 65535)
					port = p;
			}
		}
	} else {
		let first_colon = index(addr, ':');
		if (first_colon > 0 && index(substr(addr, first_colon + 1), ':') < 0) {
			let p_str = substr(addr, first_colon + 1);
			if (match(p_str, /^[0-9]+$/)) {
				let p = int(p_str);
				if (p > 0 && p <= 65535) {
					host = substr(addr, 0, first_colon);
					port = p;
				}
			}
		}
	}
	return { host: host, port: port };
}

function parse_dns_server_url(raw_spec, tag, detour_tag, resolver_tag, tag_map_lc, direct_tags) {
	let s = trim_str(raw_spec);
	if (s == '')
		return null;

	let eff_detour = detour_tag || '';
	// Honor optional Mihomo "#OUTBOUND" / "#DIRECT" suffix if shared across cn_dns/proxy_dns
	let hash_idx = index(s, '#');
	if (hash_idx > 0) {
		let suffix = trim_str(substr(s, hash_idx + 1));
		s = trim_str(substr(s, 0, hash_idx));
		if (suffix != '') {
			let slc = lc(suffix);
			if (slc == 'direct')
				eff_detour = '';
			else if (type(tag_map_lc) == 'object' && exists(tag_map_lc, slc))
				eff_detour = tag_map_lc[slc];
		}
	}

	if (s == 'local' || s == 'system' || s == 'local://')
		return { type: 'local', tag: tag };

	let scheme = 'udp';
	let rest = s;
	let sc_match = match(s, /^([A-Za-z0-9+.-]+):\/\/(.*)$/);
	if (sc_match) {
		scheme = lc(sc_match[1]);
		rest = sc_match[2];
	}

	if (scheme == 'doh' || scheme == 'https')
		scheme = 'https';
	else if (scheme == 'dot' || scheme == 'tls')
		scheme = 'tls';
	else if (scheme == 'doq' || scheme == 'quic')
		scheme = 'quic';
	else if (scheme == 'h3' || scheme == 'http3')
		scheme = 'h3';
	else if (scheme == 'tcp')
		scheme = 'tcp';
	else if (scheme == 'udp')
		scheme = 'udp';
	else
		return null;

	let hostport_str = rest;
	let path_str = '';
	let slash_idx = index(rest, '/');
	if (slash_idx >= 0) {
		hostport_str = substr(rest, 0, slash_idx);
		path_str = substr(rest, slash_idx);
	}

	let hp = parse_host_port(hostport_str, 0);
	if (!hp.host || hp.host == '')
		return null;

	let entry = {
		type: scheme,
		tag: tag,
		server: hp.host
	};
	if (hp.port > 0)
		entry.server_port = hp.port;
	if ((scheme == 'https' || scheme == 'h3') && path_str != '' && path_str != '/dns-query')
		entry.path = path_str;
	if (eff_detour != '' && lc(eff_detour) != 'direct' &&
	    !(type(direct_tags) == 'object' && exists(direct_tags, eff_detour)))
		entry.detour = eff_detour;
	if (!is_ip_literal(hp.host) && resolver_tag && resolver_tag != '' && resolver_tag != tag)
		entry.domain_resolver = resolver_tag;

	return entry;
}

function escape_regex_char(ch) {
	if (index('.+^$()[]{}|\\', ch) >= 0)
		return '\\' + ch;
	return ch;
}

function wildcard_to_regex(pat) {
	let out = '^';
	let n = length(pat);
	for (let i = 0; i < n; i++) {
		let c = substr(pat, i, 1);
		if (c == '*')
			out += '[^.]+';
		else if (c == '?')
			out += '[^.]';
		else
			out += escape_regex_char(c);
	}
	out += '$';
	return out;
}

function add_unique_str(arr, val) {
	if (type(val) != 'string' || val == '')
		return;
	if (!(val in arr))
		push(arr, val);
}

function classify_fakeip_pattern(raw_pat, domains, suffixes, regexes) {
	let p = lc(trim_str(raw_pat));
	if (p == '' || substr(p, 0, 8) == 'geosite:' || substr(p, 0, 9) == 'rule-set:')
		return;

	if (substr(p, 0, 2) == '+.') {
		let rest = substr(p, 2);
		if (rest == '')
			return;
		if (index(rest, '*') < 0 && index(rest, '?') < 0) {
			// sing-box domain_suffix without leading dot matches both exact domain and subdomains
			add_unique_str(suffixes, rest);
		} else {
			add_unique_str(regexes, '(^|\\.)' + substr(wildcard_to_regex(rest), 1));
		}
		return;
	}

	if (substr(p, 0, 2) == '*.') {
		let rest = substr(p, 2);
		if (rest == '')
			return;
		if (index(rest, '*') < 0 && index(rest, '?') < 0) {
			add_unique_str(suffixes, '.' + rest);
		} else {
			add_unique_str(regexes, '^[^.]+\\.' + substr(wildcard_to_regex(rest), 1));
		}
		return;
	}

	if (substr(p, 0, 1) == '.') {
		let rest = substr(p, 1);
		if (rest == '')
			return;
		if (index(rest, '*') < 0 && index(rest, '?') < 0)
			add_unique_str(suffixes, '.' + rest);
		else
			add_unique_str(regexes, '\\.' + substr(wildcard_to_regex(rest), 1));
		return;
	}

	if (index(p, '*') >= 0 || index(p, '?') >= 0) {
		add_unique_str(regexes, wildcard_to_regex(p));
		return;
	}

	add_unique_str(domains, p);
}

function map_log_level(lvl) {
	switch (lc(trim_str(lvl))) {
	case 'silent':
		return { disabled: true, level: 'panic', timestamp: false };
	case 'error':
		return { level: 'error', timestamp: false };
	case 'info':
		return { level: 'info', timestamp: false };
	case 'debug':
		return { level: 'debug', timestamp: false };
	case 'trace':
		return { level: 'trace', timestamp: false };
	case 'warning':
	case 'warn':
	default:
		return { level: 'warn', timestamp: false };
	}
}

function resolve_policy_target(raw_pol, tag_map_lc, direct_tag, primary_proxy_tag) {
	let p = trim_str(raw_pol);
	let plc = lc(p);
	if (plc == 'direct')
		return { action: 'route', outbound: direct_tag };
	if (plc == 'reject' || plc == 'block')
		return { action: 'reject' };
	if (plc == 'reject-drop')
		return { action: 'reject', method: 'drop' };
	if (plc == 'proxy' || plc == '')
		return { action: 'route', outbound: primary_proxy_tag };
	if (exists(tag_map_lc, plc))
		return { action: 'route', outbound: tag_map_lc[plc] };
	return { action: 'route', outbound: primary_proxy_tag };
}

function apply_target_to_rule(rule_obj, target) {
	if (target.action == 'reject') {
		rule_obj.action = 'reject';
		if (target.method)
			rule_obj.method = target.method;
	} else {
		rule_obj.outbound = target.outbound;
	}
	return rule_obj;
}

function translate_custom_rule(raw_line, tag_map_lc, direct_tag, primary_proxy_tag, ruleset_tags) {
	let s = trim_str(raw_line);
	if (s == '' || substr(s, 0, 1) == '#')
		return null;
	if (substr(s, 0, 2) == '- ')
		s = trim_str(substr(s, 2));
	if ((substr(s, 0, 1) == '"' && substr(s, -1) == '"') ||
	    (substr(s, 0, 1) == "'" && substr(s, -1) == "'"))
		s = substr(s, 1, length(s) - 2);

	let parts = split(s, ',');
	if (length(parts) < 2)
		return null;

	let rtype = uc(trim_str(parts[0]));
	if (rtype == 'MATCH' || rtype == 'FINAL') {
		let tgt = resolve_policy_target(parts[1], tag_map_lc, direct_tag, primary_proxy_tag);
		return { is_final: true, target: tgt };
	}
	if (length(parts) < 3)
		return null;

	let val = trim_str(parts[1]);
	let pol = trim_str(parts[2]);
	if (val == '' || pol == '')
		return null;

	let tgt = resolve_policy_target(pol, tag_map_lc, direct_tag, primary_proxy_tag);
	let r = {};

	switch (rtype) {
	case 'DOMAIN':
		r.domain = [ lc(val) ];
		break;
	case 'DOMAIN-SUFFIX':
		r.domain_suffix = [ lc(replace(val, /^\+\./, '')) ];
		break;
	case 'DOMAIN-KEYWORD':
		r.domain_keyword = [ lc(val) ];
		break;
	case 'DOMAIN-REGEX':
		r.domain_regex = [ val ];
		break;
	case 'IP-CIDR':
	case 'IP-CIDR6':
		r.ip_cidr = [ val ];
		break;
	case 'SRC-IP-CIDR':
		r.source_ip_cidr = [ val ];
		break;
	case 'DST-PORT':
		if (index(val, '-') > 0 || index(val, ':') > 0)
			r.port_range = [ replace(val, '-', ':') ];
		else if (match(val, /^[0-9]+$/))
			r.port = [ int(val) ];
		else
			return null;
		break;
	case 'SRC-PORT':
		if (index(val, '-') > 0 || index(val, ':') > 0)
			r.source_port_range = [ replace(val, '-', ':') ];
		else if (match(val, /^[0-9]+$/))
			r.source_port = [ int(val) ];
		else
			return null;
		break;
	case 'NETWORK':
		if (lc(val) == 'tcp' || lc(val) == 'udp' || lc(val) == 'icmp')
			r.network = [ lc(val) ];
		else
			return null;
		break;
	case 'PROCESS-NAME':
		r.process_name = [ val ];
		break;
	case 'PROCESS-PATH':
		r.process_path = [ val ];
		break;
	case 'RULE-SET':
		if (val in ruleset_tags)
			r.rule_set = [ val ];
		else
			return null;
		break;
	case 'GEOSITE':
		if (('geosite-' + lc(val)) in ruleset_tags)
			r.rule_set = [ 'geosite-' + lc(val) ];
		else if (lc(val) == 'cn')
			r.domain_suffix = [ 'cn', 'china' ];
		else
			return null;
		break;
	case 'GEOIP':
		if (lc(val) == 'private')
			r.ip_is_private = true;
		else if (('geoip-' + lc(val)) in ruleset_tags)
			r.rule_set = [ 'geoip-' + lc(val) ];
		else
			return null;
		break;
	default:
		return null;
	}

	return apply_target_to_rule(r, tgt);
}

function shallow_clone_obj(o) {
	let c = {};
	for (let k, v in o)
		c[k] = v;
	return c;
}

// --- Main Synthesis Pipeline ---
let src_path = getenv('PRISM_SRC_PROFILE') || '/etc/prism/profiles/default.json';
let dst_path = getenv('PRISM_DST_JSON') || '/var/run/prism/config.json';
let override_en = (getenv('PRISM_OVERRIDE') || '1') == '1';

let raw_text = fs.readfile(src_path);
if (raw_text == null || trim_str(raw_text) == '') {
	warn(`prism-json: profile '${src_path}' is empty or unreadable\n`);
	exit(1);
}
if (substr(raw_text, 0, 3) == '\xef\xbb\xbf')
	raw_text = substr(raw_text, 3);

let src = null;
try {
	src = json(raw_text);
} catch (e) {
	warn(`prism-json: invalid JSON in '${src_path}': ${e}\n`);
	exit(1);
}

if (type(src) != 'object') {
	warn(`prism-json: root of '${src_path}' must be a JSON object\n`);
	exit(1);
}

if (!override_en) {
	let out_raw = sprintf('%.2J\n', src);
	let tmp_raw = dst_path + '.uc.' + (getenv('PRISM_PID') || '0');
	if (!fs.writefile(tmp_raw, out_raw) || !fs.rename(tmp_raw, dst_path)) {
		fs.unlink(tmp_raw);
		warn(`prism-json: failed to write '${dst_path}'\n`);
		exit(1);
	}
	exit(0);
}

let runtime_dir = getenv('PRISM_RUNTIME_DIR') || '/var/run/prism';
let storage_dir = getenv('PRISM_STORAGE_DIR') || '/etc/prism';
let cfg_mode = lc(trim_str(getenv('PRISM_MODE') || 'rule'));
if (cfg_mode != 'global' && cfg_mode != 'direct')
	cfg_mode = 'rule';

let ipv6_en = (getenv('PRISM_IPV6') || '1') == '1';
let dp_mode = lc(trim_str(getenv('PRISM_DATAPLANE_MODE') || 'tun'));
let tun_dev = trim_str(getenv('PRISM_TUN_DEV') || 'prism0');
let tun_stack = lc(trim_str(getenv('PRISM_TUN_STACK') || 'system'));
if (tun_stack != 'system' && tun_stack != 'mixed' && tun_stack != 'gvisor')
	tun_stack = 'system';
let tun_mtu = int(getenv('PRISM_TUN_MTU') || '1500');
if (tun_mtu < 1280 || tun_mtu > 9000)
	tun_mtu = 1500;

let mixed_port = int(getenv('PRISM_MIXED_PORT') || '7890');
let tproxy_port = int(getenv('PRISM_TPROXY_PORT') || '7893');
let dns_port = int(getenv('PRISM_DNS_PORT') || '1053');
let ctrl_port = int(getenv('PRISM_CTRL_PORT') || '9090');
let ctrl_secret = getenv('PRISM_CTRL_SECRET') || '';
let ui_url = getenv('PRISM_UI_URL') || '';
let routing_mark = int(getenv('PRISM_ROUTING_MARK') || '1639');
let sniffer_en = (getenv('PRISM_SNIFFER') || '1') == '1';
let bypass_cn = (getenv('PRISM_BYPASS_CN') || '1') == '1';
let fake4 = trim_str(getenv('PRISM_FAKE4') || '198.18.0.0/15');
let fake6 = trim_str(getenv('PRISM_FAKE6') || 'fc00::/18');
let tun_addr4 = select_safe_tun_addr4(getenv('PRISM_TUN_ADDR4') || '', fake4);
let tun_addr6 = select_safe_tun_addr6(getenv('PRISM_TUN_ADDR6') || '', fake6);
let cache_db = trim_str(getenv('PRISM_CACHE_DB') || getenv('PRISM_CACHE_FILE') || (runtime_dir + '/cache-singbox.db'));
let local_dns_lines = split_lines(getenv('PRISM_LOCAL_DNS_NAMES') || '');
let xfrmi_dev = trim_str(getenv('PRISM_XFRMI_DEV') || '');
if (xfrmi_dev != '' && match(xfrmi_dev, /^[A-Za-z0-9._-]{1,15}$/) == null)
	xfrmi_dev = '';

// 1. Outbounds & Endpoints Normalization
let removed_dns_tags = [];
let removed_block_tags = [];
let direct_tags = {};
let endpoints = [];
let outbounds = [];
let tag_map_lc = {};
let seen_tags = {};
let direct_tag = null;

if (type(src.endpoints) == 'array') {
	for (let ep in src.endpoints) {
		if (type(ep) == 'object' && type(ep.tag) == 'string' && ep.tag != '') {
			if (exists(seen_tags, ep.tag))
				continue;
			let clean_ep = shallow_clone_obj(ep);
			delete clean_ep.domain_strategy;
			seen_tags[clean_ep.tag] = true;
			tag_map_lc[lc(clean_ep.tag)] = clean_ep.tag;
			push(endpoints, clean_ep);
		}
	}
}

if (type(src.outbounds) == 'array') {
	for (let ob in src.outbounds) {
		if (type(ob) != 'object' || type(ob.type) != 'string')
			continue;
		let otype = lc(ob.type);
		let otag = (type(ob.tag) == 'string' && ob.tag != '') ? ob.tag : otype;

		// sing-box 1.13+ removed 'dns' outbound in favor of 'hijack-dns' rule action
		if (otype == 'dns') {
			add_unique_str(removed_dns_tags, otag);
			continue;
		}
		if (exists(seen_tags, otag))
			continue;

		let clean_ob = {};
		for (let k, v in ob) {
			// Strip deprecated outbound 'domain_strategy' (replaced by route.default_domain_resolver)
			if (k == 'domain_strategy')
				continue;
			// Strip deprecated direct outbound destination override fields
			if (otype == 'direct' && (k == 'override_address' || k == 'override_port' || k == 'proxy_protocol'))
				continue;
			clean_ob[k] = v;
		}
		clean_ob.tag = otag;

		if (otype == 'direct') {
			direct_tags[otag] = true;
			if (direct_tag == null)
				direct_tag = otag;
		}
		if (otype == 'block')
			add_unique_str(removed_block_tags, otag);

		seen_tags[otag] = true;
		tag_map_lc[lc(otag)] = otag;
		push(outbounds, clean_ob);
	}
}

if (direct_tag == null) {
	direct_tag = 'direct';
	if (exists(seen_tags, direct_tag))
		direct_tag = 'prism-direct';
	seen_tags[direct_tag] = true;
	direct_tags[direct_tag] = true;
	tag_map_lc[lc(direct_tag)] = direct_tag;
	push(outbounds, { type: 'direct', tag: direct_tag });
}
tag_map_lc['direct'] = direct_tag;

let xfrmi_tag = '';
if (xfrmi_dev != '') {
	xfrmi_tag = 'XFRMI-DIRECT';
	if (!exists(seen_tags, xfrmi_tag)) {
		seen_tags[xfrmi_tag] = true;
		tag_map_lc['xfrmi-direct'] = xfrmi_tag;
		push(outbounds, {
			type: 'direct',
			tag: xfrmi_tag,
			bind_interface: xfrmi_dev
		});
	}
}

function resolve_non_direct_detour(raw_det) {
	if (type(raw_det) != 'string')
		return '';
	let t = trim_str(raw_det);
	if (t == '' || lc(t) == 'direct' || (t in removed_dns_tags) || (t in removed_block_tags))
		return '';
	let resolved = '';
	if (exists(seen_tags, t))
		resolved = t;
	else if (exists(tag_map_lc, lc(t)))
		resolved = tag_map_lc[lc(t)];
	if (resolved == '' || exists(direct_tags, resolved) || (resolved in removed_block_tags))
		return '';
	return resolved;
}

// Clean selector / urltest member references to removed dns tags or missing tags
for (let ob in outbounds) {
	let otype = lc(ob.type);
	if ((otype == 'selector' || otype == 'urltest') && type(ob.outbounds) == 'array') {
		let valid_members = [];
		for (let m in ob.outbounds) {
			if (type(m) != 'string' || (m in removed_dns_tags))
				continue;
			if (exists(seen_tags, m))
				add_unique_str(valid_members, m);
			else if (lc(m) == 'direct')
				add_unique_str(valid_members, direct_tag);
		}
		if (otype == 'selector' && xfrmi_tag != '' && !(xfrmi_tag in valid_members))
			push(valid_members, xfrmi_tag);
		if (length(valid_members) == 0)
			push(valid_members, direct_tag);
		ob.outbounds = valid_members;
		if (type(ob['default']) == 'string' && !(ob['default'] in valid_members))
			delete ob['default'];
	}
}

// Identify primary proxy outbound tag
let primary_proxy_tag = null;
for (let ob in outbounds) {
	let otype = lc(ob.type);
	if (otype == 'selector' && match(ob.tag, /^(proxy|PROXY|select|节点选择|代理)$/i)) {
		primary_proxy_tag = ob.tag;
		break;
	}
}
if (primary_proxy_tag == null) {
	for (let ob in outbounds) {
		let otype = lc(ob.type);
		if (otype == 'selector' || otype == 'urltest') {
			primary_proxy_tag = ob.tag;
			break;
		}
	}
}
if (primary_proxy_tag == null) {
	for (let ob in outbounds) {
		let otype = lc(ob.type);
		if (otype != 'direct' && otype != 'block') {
			primary_proxy_tag = ob.tag;
			break;
		}
	}
}
if (primary_proxy_tag == null && length(endpoints) > 0)
	primary_proxy_tag = endpoints[0].tag;

if (primary_proxy_tag == null) {
	primary_proxy_tag = 'PROXY';
	if (!exists(seen_tags, primary_proxy_tag)) {
		seen_tags[primary_proxy_tag] = true;
		tag_map_lc['proxy'] = primary_proxy_tag;
		unshift(outbounds, {
			type: 'selector',
			tag: primary_proxy_tag,
			outbounds: [ direct_tag ],
			'default': direct_tag
		});
	}
}

// 2. Inbounds (TUN + optional TPROXY in hybrid mode + Mixed + DNS listener)
let listen_addr = ipv6_en ? '::' : '0.0.0.0';
let tun_addrs = [ tun_addr4 ];
if (ipv6_en)
	push(tun_addrs, tun_addr6);

let inbounds = [
	{
		type: 'tun',
		tag: 'tun-in',
		interface_name: tun_dev,
		address: tun_addrs,
		mtu: tun_mtu,
		auto_route: false,
		strict_route: false,
		stack: tun_stack
	}
];

if (dp_mode == 'hybrid') {
	push(inbounds, {
		type: 'tproxy',
		tag: 'tproxy-in',
		listen: listen_addr,
		listen_port: tproxy_port,
		network: 'tcp'
	});
}

push(inbounds, {
	type: 'mixed',
	tag: 'mixed-in',
	listen: listen_addr,
	listen_port: mixed_port
});

push(inbounds, {
	type: 'direct',
	tag: 'dns-in',
	listen: listen_addr,
	listen_port: dns_port
});

// 3. DNS Servers & Rules (Native sing-box v1.14 typed format; built ahead of rule_sets/outbounds resolver sanitization)
let cn_dns_lines = split_lines(getenv('PRISM_CN_DNS') || '');
if (length(cn_dns_lines) == 0)
	cn_dns_lines = [ '223.5.5.5', '119.29.29.29' ];

let proxy_dns_lines = split_lines(getenv('PRISM_PROXY_DNS') || '');
if (length(proxy_dns_lines) == 0)
	proxy_dns_lines = [ 'https://1.1.1.1/dns-query', 'tls://8.8.8.8:853' ];

let node_dns_lines = split_lines(getenv('PRISM_NODE_DNS') || '');

let dns_servers = [];
let valid_dns_tags = {};
let direct_dns_tag = null;
let bootstrap_ip_dns_tag = null;

for (let i = 0; i < length(cn_dns_lines); i++) {
	let t = (i == 0) ? 'dns-direct' : ('dns-direct-' + (i + 1));
	let srv = parse_dns_server_url(cn_dns_lines[i], t, '', bootstrap_ip_dns_tag, tag_map_lc, direct_tags);
	if (srv) {
		if (direct_dns_tag == null)
			direct_dns_tag = t;
		if (bootstrap_ip_dns_tag == null && srv.server && is_ip_literal(srv.server))
			bootstrap_ip_dns_tag = t;
		valid_dns_tags[t] = true;
		push(dns_servers, srv);
	}
}

if (direct_dns_tag == null) {
	direct_dns_tag = 'dns-direct';
	bootstrap_ip_dns_tag = 'dns-direct';
	valid_dns_tags['dns-direct'] = true;
	push(dns_servers, { type: 'udp', tag: 'dns-direct', server: '223.5.5.5' });
}
if (bootstrap_ip_dns_tag == null) {
	bootstrap_ip_dns_tag = 'dns-bootstrap';
	valid_dns_tags['dns-bootstrap'] = true;
	push(dns_servers, { type: 'udp', tag: 'dns-bootstrap', server: '223.5.5.5' });
}
// Ensure non-IP cn_dns entries added before bootstrap_ip_dns_tag was created get domain_resolver
for (let srv in dns_servers) {
	if (srv.server && !is_ip_literal(srv.server) && !srv.domain_resolver && srv.tag != bootstrap_ip_dns_tag)
		srv.domain_resolver = bootstrap_ip_dns_tag;
}

let remote_dns_tag = null;
let remote_detour = (cfg_mode == 'direct' || exists(direct_tags, primary_proxy_tag)) ? '' : primary_proxy_tag;
for (let i = 0; i < length(proxy_dns_lines); i++) {
	let t = (i == 0) ? 'dns-remote' : ('dns-remote-' + (i + 1));
	let srv = parse_dns_server_url(proxy_dns_lines[i], t, remote_detour, bootstrap_ip_dns_tag, tag_map_lc, direct_tags);
	if (srv) {
		if (remote_dns_tag == null)
			remote_dns_tag = t;
		valid_dns_tags[t] = true;
		push(dns_servers, srv);
	}
}
if (remote_dns_tag == null)
	remote_dns_tag = direct_dns_tag;

let node_dns_tag = null;
for (let i = 0; i < length(node_dns_lines); i++) {
	let t = (i == 0) ? 'dns-node' : ('dns-node-' + (i + 1));
	let srv = parse_dns_server_url(node_dns_lines[i], t, '', bootstrap_ip_dns_tag, tag_map_lc, direct_tags);
	if (srv) {
		if (node_dns_tag == null)
			node_dns_tag = t;
		valid_dns_tags[t] = true;
		push(dns_servers, srv);
	}
}

let fakeip_srv = {
	type: 'fakeip',
	tag: 'dns-fakeip',
	inet4_range: fake4 != '' ? fake4 : '198.18.0.0/15'
};
if (ipv6_en && fake6 != '')
	fakeip_srv.inet6_range = fake6;
valid_dns_tags['dns-fakeip'] = true;
push(dns_servers, fakeip_srv);

let local_dhcp_dns_tag = null;
let local_fip_domains = [];
let local_fip_suffixes = [];
let local_fip_regexes = [];
for (let pat in local_dns_lines)
	classify_fakeip_pattern(pat, local_fip_domains, local_fip_suffixes, local_fip_regexes);
if (length(local_fip_domains) > 0 || length(local_fip_suffixes) > 0 || length(local_fip_regexes) > 0) {
	local_dhcp_dns_tag = 'dns-local-dhcp';
	valid_dns_tags[local_dhcp_dns_tag] = true;
	push(dns_servers, {
		type: 'udp',
		tag: local_dhcp_dns_tag,
		server: '127.0.0.1',
		server_port: 53
	});
}

function is_domain_proxy_dialer(obj) {
	if (type(obj) != 'object')
		return false;
	let ot = obj.type || '';
	if (ot == '' || ot == 'direct' || ot == 'block' || ot == 'dns' || ot == 'selector' || ot == 'urltest')
		return false;
	if (type(obj.server) == 'string' && obj.server != '' && !is_ip_literal(obj.server))
		return true;
	if (type(obj.peers) == 'array') {
		for (let peer in obj.peers) {
			if (type(peer) == 'object' && type(peer.address) == 'string' &&
			    peer.address != '' && !is_ip_literal(peer.address))
				return true;
		}
	}
	return false;
}

function sanitize_dialer_fields(obj, use_node_dns) {
	if (type(obj) != 'object')
		return;
	if (exists(obj, 'detour')) {
		let det = (cfg_mode == 'direct') ? '' : resolve_non_direct_detour(obj.detour);
		if (det == '' || det == obj.tag)
			delete obj.detour;
		else
			obj.detour = det;
	}
	let apply_node = use_node_dns && node_dns_tag != null && is_domain_proxy_dialer(obj);
	let fallback_dr = apply_node ? node_dns_tag : bootstrap_ip_dns_tag;
	if (exists(obj, 'domain_resolver')) {
		if (type(obj.domain_resolver) == 'string') {
			if (!exists(valid_dns_tags, obj.domain_resolver))
				obj.domain_resolver = fallback_dr;
		} else if (type(obj.domain_resolver) == 'object') {
			let dr = shallow_clone_obj(obj.domain_resolver);
			if (type(dr.server) != 'string' || !exists(valid_dns_tags, dr.server))
				dr.server = fallback_dr;
			obj.domain_resolver = dr;
		} else if (apply_node) {
			obj.domain_resolver = node_dns_tag;
		} else {
			delete obj.domain_resolver;
		}
	} else if (apply_node) {
		obj.domain_resolver = node_dns_tag;
	}
}

for (let ob in outbounds)
	sanitize_dialer_fields(ob, true);
for (let ep in endpoints)
	sanitize_dialer_fields(ep, true);

let http_clients = [];
if (type(src.http_clients) == 'array') {
	for (let hc in src.http_clients) {
		if (type(hc) != 'object')
			continue;
		let clean_hc = shallow_clone_obj(hc);
		delete clean_hc.domain_strategy;
		sanitize_dialer_fields(clean_hc, false);
		push(http_clients, clean_hc);
	}
}

// 4. Rule Sets (preserve user rule_set, migrate download_detour -> http_client.detour, auto-attach local .srs)
let rule_sets = [];
let ruleset_tags = [];

if (type(src.route) == 'object' && type(src.route.rule_set) == 'array') {
	for (let rs in src.route.rule_set) {
		if (type(rs) != 'object' || rs.tag == null)
			continue;
		let clean_rs = {};
		let legacy_dl_detour = null;
		for (let k, v in rs) {
			if (k == 'download_detour') {
				legacy_dl_detour = v;
				continue;
			}
			clean_rs[k] = v;
		}
		if (lc(clean_rs.type || '') == 'remote') {
			if (type(clean_rs.http_client) == 'object') {
				let hc_obj = shallow_clone_obj(clean_rs.http_client);
				delete hc_obj.domain_strategy;
				sanitize_dialer_fields(hc_obj);
				clean_rs.http_client = hc_obj;
			} else if (clean_rs.http_client == null && legacy_dl_detour != null && cfg_mode != 'direct') {
				let migrated_det = resolve_non_direct_detour(legacy_dl_detour);
				if (migrated_det == '' && lc(trim_str(legacy_dl_detour)) != 'direct' && !exists(direct_tags, primary_proxy_tag))
					migrated_det = primary_proxy_tag;
				if (migrated_det != '')
					clean_rs.http_client = { detour: migrated_det };
			}
		}
		push(rule_sets, clean_rs);
		if (type(rs.tag) == 'string')
			add_unique_str(ruleset_tags, rs.tag);
		else if (type(rs.tag) == 'array') {
			for (let t in rs.tag)
				add_unique_str(ruleset_tags, t);
		}
	}
}

function file_nonempty(p) {
	let st = fs.stat(p);
	return st != null && st.type == 'file' && st.size > 0;
}

let srs_geoip_runtime = runtime_dir + '/geoip-cn.srs';
let srs_geoip_store = storage_dir + '/geodata/geoip-cn.srs';
if (!('geoip-cn' in ruleset_tags) && (file_nonempty(srs_geoip_runtime) || file_nonempty(srs_geoip_store))) {
	push(rule_sets, {
		type: 'local',
		tag: 'geoip-cn',
		format: 'binary',
		path: file_nonempty(srs_geoip_runtime) ? srs_geoip_runtime : srs_geoip_store
	});
	push(ruleset_tags, 'geoip-cn');
}

let srs_geosite_runtime = runtime_dir + '/geosite-cn.srs';
let srs_geosite_store = storage_dir + '/geodata/geosite-cn.srs';
if (!('geosite-cn' in ruleset_tags) && (file_nonempty(srs_geosite_runtime) || file_nonempty(srs_geosite_store))) {
	push(rule_sets, {
		type: 'local',
		tag: 'geosite-cn',
		format: 'binary',
		path: file_nonempty(srs_geosite_runtime) ? srs_geosite_runtime : srs_geosite_store
	});
	push(ruleset_tags, 'geosite-cn');
}

// 5. Route Rules (DNS hijack, Sniff, Clash Mode, Custom Rules, WAN ACL, User Rules, CN Bypass)
let route_rules = [
	{ inbound: [ 'dns-in' ], action: 'hijack-dns' }
];
if (sniffer_en)
	push(route_rules, { action: 'sniff' });
push(route_rules, { protocol: 'dns', action: 'hijack-dns' });
push(route_rules, { ip_is_private: true, outbound: direct_tag });
push(route_rules, { clash_mode: 'direct', outbound: direct_tag });
push(route_rules, { clash_mode: 'global', outbound: primary_proxy_tag });

let custom_final_override = null;
for (let cr_line in split_lines(getenv('PRISM_CUSTOM_RULES') || '')) {
	let tr = translate_custom_rule(cr_line, tag_map_lc, direct_tag, primary_proxy_tag, ruleset_tags);
	if (!tr)
		continue;
	if (tr.is_final) {
		if (tr.target.action == 'route')
			custom_final_override = tr.target.outbound;
		continue;
	}
	push(route_rules, tr);
}

let acl_wan_mode = lc(trim_str(getenv('PRISM_ACL_WAN_MODE') || 'disabled'));
let acl_wan_cidrs = [];
for (let tok in split(trim_str(getenv('PRISM_ACL_WAN_V4') || ''), /[ \t,]+/))
	if (tok != '')
		add_unique_str(acl_wan_cidrs, tok);
if (ipv6_en) {
	for (let tok in split(trim_str(getenv('PRISM_ACL_WAN_V6') || ''), /[ \t,]+/))
		if (tok != '')
			add_unique_str(acl_wan_cidrs, tok);
}

if (length(acl_wan_cidrs) > 0) {
	if (acl_wan_mode == 'blacklist') {
		push(route_rules, {
			ip_cidr: acl_wan_cidrs,
			outbound: direct_tag
		});
	} else if (acl_wan_mode == 'whitelist') {
		push(route_rules, {
			ip_cidr: acl_wan_cidrs,
			outbound: primary_proxy_tag
		});
		push(route_rules, {
			ip_cidr: ipv6_en ? [ '0.0.0.0/0', '::/0' ] : [ '0.0.0.0/0' ],
			outbound: direct_tag
		});
	}
}

// Sanitize & preserve user route.rules (including nested logical sub-rules)
function sanitize_rule_node(r, is_subrule, depth) {
	if (type(r) != 'object' || depth > 6)
		return null;

	if (!is_subrule) {
		if (r.action == 'sniff' && length(keys(r)) == 1)
			return null;
		if ((r.protocol == 'dns' || (type(r.protocol) == 'array' && length(r.protocol) == 1 && r.protocol[0] == 'dns')) &&
		    (r.action == 'hijack-dns' || (type(r.outbound) == 'string' && (r.outbound in removed_dns_tags))))
			return null;
	}

	let clean = {};
	let has_match = false;
	let add_rs = [];

	if (r.type == 'logical') {
		if (type(r.rules) != 'array')
			return null;
		let sub_clean = [];
		for (let sr in r.rules) {
			let c_sr = sanitize_rule_node(sr, true, depth + 1);
			if (c_sr)
				push(sub_clean, c_sr);
		}
		if (length(sub_clean) == 0)
			return null;
		clean.type = 'logical';
		clean.mode = (lc(r.mode || '') == 'or') ? 'or' : 'and';
		clean.rules = sub_clean;
		if (r.invert === true)
			clean.invert = true;
		if (!is_subrule) {
			for (let ak in [ 'action', 'outbound', 'method', 'no_drop', 'sniffer', 'timeout', 'strategy', 'server' ]) {
				if (exists(r, ak))
					clean[ak] = r[ak];
			}
		}
		has_match = true;
	} else {
		for (let k, v in r) {
			if (k == 'inbound')
				continue;
			if (is_subrule && (k == 'action' || k == 'outbound' || k == 'method' || k == 'no_drop'))
				continue;
			if (k == 'geosite') {
				let arr = (type(v) == 'array') ? v : [ v ];
				for (let g in arr) {
					if (type(g) == 'string' && (('geosite-' + lc(g)) in ruleset_tags))
						add_unique_str(add_rs, 'geosite-' + lc(g));
				}
				continue;
			}
			if (k == 'geoip') {
				let arr = (type(v) == 'array') ? v : [ v ];
				for (let g in arr) {
					if (type(g) != 'string')
						continue;
					if (lc(g) == 'private') {
						clean.ip_is_private = true;
						has_match = true;
					} else if (('geoip-' + lc(g)) in ruleset_tags) {
						add_unique_str(add_rs, 'geoip-' + lc(g));
					}
				}
				continue;
			}
			if (k == 'rule_set_ipcidr_match_source') {
				clean.rule_set_ip_cidr_match_source = v;
				has_match = true;
				continue;
			}
			if (k == 'rule_set') {
				let arr = (type(v) == 'array') ? v : [ v ];
				for (let rs_tag in arr) {
					if (type(rs_tag) == 'string' && (rs_tag in ruleset_tags))
						add_unique_str(add_rs, rs_tag);
				}
				continue;
			}
			if (k != 'action' && k != 'outbound' && k != 'method' && k != 'no_drop' && k != 'type' && k != 'invert')
				has_match = true;
			clean[k] = v;
		}

		if (length(add_rs) > 0) {
			clean.rule_set = add_rs;
			has_match = true;
		}
	}

	if (!has_match)
		return null;
	if (is_subrule)
		return clean;

	if (type(clean.outbound) == 'string') {
		let ob_tag = clean.outbound;
		if (ob_tag in removed_dns_tags) {
			delete clean.outbound;
			clean.action = 'hijack-dns';
		} else if (!exists(seen_tags, ob_tag)) {
			let oblc = lc(ob_tag);
			if (oblc == 'block' || oblc == 'reject') {
				delete clean.outbound;
				clean.action = 'reject';
			} else if (exists(tag_map_lc, oblc)) {
				clean.outbound = tag_map_lc[oblc];
			} else {
				clean.outbound = primary_proxy_tag;
			}
		}
	}

	if (!clean.action && !clean.outbound)
		return null;

	return clean;
}

if (type(src.route) == 'object' && type(src.route.rules) == 'array') {
	for (let ur in src.route.rules) {
		let sr = sanitize_rule_node(ur, false, 0);
		if (sr)
			push(route_rules, sr);
	}
}

function has_direct_ruleset_rule(rules_arr, rs_name, d_tag, d_tags) {
	for (let item in rules_arr) {
		if (type(item) != 'object' || item.type == 'logical' || item.invert === true)
			continue;
		if (item.action && item.action != 'route')
			continue;
		let is_dir = (item.outbound == d_tag) ||
		             (type(d_tags) == 'object' && type(item.outbound) == 'string' && exists(d_tags, item.outbound));
		if (!is_dir)
			continue;
		let only_rs = true;
		for (let k, v in item) {
			if (k == 'rule_set' || k == 'outbound' || k == 'action')
				continue;
			if (k == 'invert' && v === false)
				continue;
			only_rs = false;
			break;
		}
		if (!only_rs)
			continue;
		if ((type(item.rule_set) == 'array' && (rs_name in item.rule_set)) ||
		    (type(item.rule_set) == 'string' && item.rule_set == rs_name))
			return true;
	}
	return false;
}

if (bypass_cn && cfg_mode != 'global' && acl_wan_mode != 'whitelist') {
	push(route_rules, {
		domain_suffix: [ 'cn', 'china' ],
		outbound: direct_tag
	});
	if (('geosite-cn' in ruleset_tags) && !has_direct_ruleset_rule(route_rules, 'geosite-cn', direct_tag, direct_tags)) {
		push(route_rules, {
			rule_set: [ 'geosite-cn' ],
			outbound: direct_tag
		});
	}
	if (('geoip-cn' in ruleset_tags) && !has_direct_ruleset_rule(route_rules, 'geoip-cn', direct_tag, direct_tags)) {
		push(route_rules, {
			rule_set: [ 'geoip-cn' ],
			outbound: direct_tag
		});
	}
}

let route_final = primary_proxy_tag;
if (cfg_mode == 'direct') {
	route_final = direct_tag;
} else if (custom_final_override != null) {
	route_final = custom_final_override;
} else if (type(src.route) == 'object' && type(src.route.final) == 'string' && exists(seen_tags, src.route.final)) {
	route_final = src.route.final;
}

let route_obj = {
	rules: route_rules,
	final: route_final,
	auto_detect_interface: false,
	default_mark: routing_mark,
	default_domain_resolver: bootstrap_ip_dns_tag
};
if (length(rule_sets) > 0)
	route_obj.rule_set = rule_sets;

// 5b. Topological Order-Preserving DNS Rules (T-10)
// Certify rule_set tags that contain domain rules (never pure-IP sets, which sing-box v1.14
// rejects in non-legacy DNS rules without match_response).
function headless_rules_have_non_ip(arr, depth) {
	if (type(arr) != 'array' || depth > 6)
		return false;
	for (let hr in arr) {
		if (type(hr) != 'object')
			continue;
		if (hr.type == 'logical' && type(hr.rules) == 'array') {
			if (headless_rules_have_non_ip(hr.rules, depth + 1))
				return true;
			continue;
		}
		for (let hk in [ 'domain', 'domain_suffix', 'domain_keyword', 'domain_regex', 'query_type' ]) {
			let hv = hr[hk];
			if ((type(hv) == 'string' && hv != '') || (type(hv) == 'array' && length(hv) > 0))
				return true;
		}
	}
	return false;
}

function is_ip_only_ruleset_name(s) {
	return match(lc(s || ''), /(^|[-_./])(geoip|ipcidr|ip[-_.]?cidr|cncidr)($|[-_./])/) != null;
}

let dns_ruleset_tags = {};
for (let rs in rule_sets) {
	if (type(rs) != 'object' || type(rs.tag) != 'string' || rs.tag == '')
		continue;
	let rtag = rs.tag;
	let rstype = lc(rs.type || '');
	let rsfmt = lc(rs.format || '');
	if (rstype == 'inline') {
		if (headless_rules_have_non_ip(rs.rules, 0))
			dns_ruleset_tags[rtag] = true;
		continue;
	}
	if (rstype == 'local' && rsfmt == 'source' && type(rs.path) == 'string' && file_nonempty(rs.path)) {
		let rs_txt = fs.readfile(rs.path);
		if (rs_txt != null) {
			try {
				let rs_doc = json(rs_txt);
				if (type(rs_doc) == 'object' && headless_rules_have_non_ip(rs_doc.rules, 0))
					dns_ruleset_tags[rtag] = true;
			} catch (e) {}
		}
		continue;
	}
	let hint = lc(rtag + ' ' + (rs.url || '') + ' ' + (rs.path || ''));
	if (!is_ip_only_ruleset_name(rtag) && !is_ip_only_ruleset_name(hint) &&
	    (match(lc(rtag), /^geosite([-_.]|$)/) != null ||
	     match(hint, /(sing-geosite|\/geosite\/|\/geosite[-_.])/) != null)) {
		dns_ruleset_tags[rtag] = true;
	}
}

if (type(src.dns) == 'object' && type(src.dns.rules) == 'array') {
	for (let udr in src.dns.rules) {
		if (type(udr) != 'object' || udr.match_response)
			continue;
		let urs = udr.rule_set;
		let uarr = (type(urs) == 'array') ? urs : ((type(urs) == 'string') ? [ urs ] : []);
		for (let ut in uarr) {
			if (type(ut) == 'string' && (ut in ruleset_tags) && !is_ip_only_ruleset_name(ut))
				dns_ruleset_tags[ut] = true;
		}
	}
}

function extract_dns_mirror_match(r) {
	if (type(r) != 'object' || r.type == 'logical' || r.invert === true)
		return null;
	for (let k, v in r) {
		if (k == 'domain' || k == 'domain_suffix' || k == 'domain_keyword' ||
		    k == 'domain_regex' || k == 'rule_set' ||
		    k == 'action' || k == 'outbound' || k == 'method' || k == 'no_drop')
			continue;
		return null;
	}

	let m = {};
	let has_dom = false;
	for (let dk in [ 'domain', 'domain_suffix', 'domain_keyword', 'domain_regex' ]) {
		if (!exists(r, dk))
			continue;
		let dv = r[dk];
		if (type(dv) == 'string' && dv != '') {
			m[dk] = [ dv ];
			has_dom = true;
		} else if (type(dv) == 'array' && length(dv) > 0) {
			m[dk] = dv;
			has_dom = true;
		}
	}

	if (exists(r, 'rule_set')) {
		let orig_rs = (type(r.rule_set) == 'array') ? r.rule_set :
		              ((type(r.rule_set) == 'string' && r.rule_set != '') ? [ r.rule_set ] : []);
		let safe_rs = [];
		for (let rt in orig_rs) {
			if (type(rt) == 'string' && exists(dns_ruleset_tags, rt))
				add_unique_str(safe_rs, rt);
		}
		if (has_dom) {
			if (length(safe_rs) != length(orig_rs))
				return null;
			if (length(safe_rs) > 0)
				m.rule_set = safe_rs;
		} else {
			if (length(safe_rs) == 0)
				return null;
			m.rule_set = safe_rs;
		}
	}

	if (!has_dom && !exists(m, 'rule_set'))
		return null;
	return m;
}

let fip_domains = [];
let fip_suffixes = [];
let fip_regexes = [];
for (let pat in split_lines(getenv('PRISM_FAKEIP_FILTER') || ''))
	classify_fakeip_pattern(pat, fip_domains, fip_suffixes, fip_regexes);

if (bypass_cn && cfg_mode != 'global' && acl_wan_mode == 'whitelist') {
	add_unique_str(fip_suffixes, 'cn');
	add_unique_str(fip_suffixes, 'china');
}

let dns_rules = [
	{ clash_mode: 'direct', server: direct_dns_tag }
];

if (local_dhcp_dns_tag != null) {
	let local_dhcp_rule = { server: local_dhcp_dns_tag };
	if (length(local_fip_domains) > 0)
		local_dhcp_rule.domain = local_fip_domains;
	if (length(local_fip_suffixes) > 0)
		local_dhcp_rule.domain_suffix = local_fip_suffixes;
	if (length(local_fip_regexes) > 0)
		local_dhcp_rule.domain_regex = local_fip_regexes;
	push(dns_rules, local_dhcp_rule);
}

if (length(fip_domains) > 0 || length(fip_suffixes) > 0 || length(fip_regexes) > 0) {
	let fip_bypass_rule = { server: direct_dns_tag };
	if (length(fip_domains) > 0)
		fip_bypass_rule.domain = fip_domains;
	if (length(fip_suffixes) > 0)
		fip_bypass_rule.domain_suffix = fip_suffixes;
	if (length(fip_regexes) > 0)
		fip_bypass_rule.domain_regex = fip_regexes;
	push(dns_rules, fip_bypass_rule);
}

push(dns_rules, {
	clash_mode: 'global',
	query_type: [ 'A', 'AAAA' ],
	server: 'dns-fakeip',
	rewrite_ttl: 1
});
push(dns_rules, {
	clash_mode: 'global',
	query_type: [ 'HTTPS', 'SVCB' ],
	action: 'predefined',
	rcode: 'NOERROR'
});
push(dns_rules, {
	clash_mode: 'global',
	server: remote_dns_tag
});

function dns_mirror_key(dm) {
	let canon = {};
	for (let k in [ 'domain', 'domain_suffix', 'domain_keyword', 'domain_regex', 'rule_set' ]) {
		if (!exists(dm, k) || type(dm[k]) != 'array')
			continue;
		let vals = [];
		for (let v in dm[k]) {
			if (type(v) == 'string')
				add_unique_str(vals, v);
		}
		sort(vals);
		canon[k] = vals;
	}
	return sprintf('%J', canon);
}

if (cfg_mode != 'direct') {
	let seen_dns_mirrors = {};
	for (let rr in route_rules) {
		let dm = extract_dns_mirror_match(rr);
		if (!dm)
			continue;

		let is_rej = (rr.action == 'reject' ||
		              (type(rr.outbound) == 'string' && (rr.outbound in removed_block_tags)));
		let is_route = (!rr.action || rr.action == 'route') && type(rr.outbound) == 'string';
		if (!is_rej && !is_route)
			continue;

		let dm_key = dns_mirror_key(dm);
		if (exists(seen_dns_mirrors, dm_key))
			continue;
		seen_dns_mirrors[dm_key] = true;

		if (is_rej) {
			let dr_rej = shallow_clone_obj(dm);
			dr_rej.action = 'reject';
			if (rr.method == 'drop')
				dr_rej.method = 'drop';
			push(dns_rules, dr_rej);
			continue;
		}

		if (is_route) {
			if (exists(direct_tags, rr.outbound)) {
				let dr_dir = shallow_clone_obj(dm);
				dr_dir.server = direct_dns_tag;
				push(dns_rules, dr_dir);
			} else {
				let dr_fip = shallow_clone_obj(dm);
				dr_fip.query_type = [ 'A', 'AAAA' ];
				dr_fip.server = 'dns-fakeip';
				dr_fip.rewrite_ttl = 1;
				push(dns_rules, dr_fip);

				let dr_https = shallow_clone_obj(dm);
				dr_https.query_type = [ 'HTTPS', 'SVCB' ];
				dr_https.action = 'predefined';
				dr_https.rcode = 'NOERROR';
				push(dns_rules, dr_https);

				let dr_rem = shallow_clone_obj(dm);
				dr_rem.server = remote_dns_tag;
				push(dns_rules, dr_rem);
			}
		}
	}

	push(dns_rules, {
		query_type: [ 'A', 'AAAA' ],
		server: 'dns-fakeip',
		rewrite_ttl: 1
	});
	push(dns_rules, {
		query_type: [ 'HTTPS', 'SVCB' ],
		action: 'predefined',
		rcode: 'NOERROR'
	});
}

let dns_obj = {
	servers: dns_servers,
	rules: dns_rules,
	final: (cfg_mode == 'direct') ? direct_dns_tag : remote_dns_tag,
	strategy: ipv6_en ? 'prefer_ipv4' : 'ipv4_only',
	reverse_mapping: true
};

// 6. Experimental (CacheFile + ClashAPI + preserve user debug / v2ray_api)
let exp_obj = {};
if (type(src.experimental) == 'object') {
	if (type(src.experimental.debug) == 'object')
		exp_obj.debug = src.experimental.debug;
	if (type(src.experimental.v2ray_api) == 'object')
		exp_obj.v2ray_api = src.experimental.v2ray_api;
}

exp_obj.cache_file = {
	enabled: true,
	path: cache_db,
	store_fakeip: true,
	store_rdrc: true
};

let clash_api_obj = {
	external_controller: '0.0.0.0:' + ctrl_port,
	external_ui: runtime_dir + '/ui',
	default_mode: cfg_mode,
	access_control_allow_origin: [ '*' ],
	access_control_allow_private_network: true
};
if (ui_url != '')
	clash_api_obj.external_ui_download_url = ui_url;
if (ctrl_secret != '')
	clash_api_obj.secret = ctrl_secret;
exp_obj.clash_api = clash_api_obj;

// 7. Assemble Complete sing-box v1.14 Config
let final_cfg = {
	log: map_log_level(getenv('PRISM_LOG_LEVEL') || 'warning'),
	dns: dns_obj,
	inbounds: inbounds,
	outbounds: outbounds,
	route: route_obj,
	experimental: exp_obj
};

if (type(src.ntp) == 'object')
	final_cfg.ntp = src.ntp;
if (type(src.certificate) == 'object')
	final_cfg.certificate = src.certificate;
if (type(src.certificate_providers) == 'array' && length(src.certificate_providers) > 0)
	final_cfg.certificate_providers = src.certificate_providers;
if (length(http_clients) > 0)
	final_cfg.http_clients = http_clients;
if (length(endpoints) > 0)
	final_cfg.endpoints = endpoints;
if (type(src.services) == 'array' && length(src.services) > 0)
	final_cfg.services = src.services;

let rendered = sprintf('%.2J\n', final_cfg);
let tmp_dst = dst_path + '.uc.' + (getenv('PRISM_PID') || '0');
if (!fs.writefile(tmp_dst, rendered) || !fs.rename(tmp_dst, dst_path)) {
	fs.unlink(tmp_dst);
	warn(`prism-json: failed to write output '${dst_path}'\n`);
	exit(1);
}
exit(0);
