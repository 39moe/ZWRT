// SPDX-License-Identifier: Apache-2.0
// Shanghai Telecom IPTV EPG playlist fetcher for zte-iptv-msd
// (optional zte-iptv-epg-shanghai extension package).
// Runs under standalone ucode; uses curl + openssl (no Python).

import { popen, readfile, writefile, unlink, rename, stat, mkdir } from 'fs';
import { cursor } from 'uci';

const WORKDIR = '/var/run/zte-iptv-msd';
const M3U_PATH = WORKDIR + '/playlist.m3u';
const STATUS_PATH = WORKDIR + '/playlist.status.json';
const TMP_BODY = WORKDIR + '/.playlist.http.body';
const TMP_JAR = WORKDIR + '/.playlist.cookies';
const TMP_AES_OUT = WORKDIR + '/.playlist.aes.out';
const TMP_AES_KEY = 'e10adc3949ba59abbe56e057f20f883e'; // MD5("123456")
const USER_AGENT = 'webkit;Resolution(PAL,720P,1080P,2106P,4K)';
const FIXED_UPDATE_TIME = '20230301175307';

const PID_NAMES = {
	'6000130': '北京卫视4K',
	'6000133': '广东卫视4K',
	'6000134': '深圳卫视4K',
	'6000138': '东方卫视4K',
	'6000139': '浙江卫视4K',
	'6000140': '湖南卫视4K',
	'6000141': '江苏卫视4K',
	'6000142': '四川卫视4K',
	'6000143': '山东卫视4K'
};

function shq(s) {
	let out = "'";
	for (let i = 0; i < length(s); i++) {
		let ch = substr(s, i, 1);
		if (ch == "'")
			out += "'\\''";
		else
			out += ch;
	}
	return out + "'";
}

function urlencode(s) {
	let out = '';
	for (let i = 0; i < length(s); i++) {
		let c = ord(s, i);
		let ch = substr(s, i, 1);
		if ((c >= 48 && c <= 57) || (c >= 65 && c <= 90) || (c >= 97 && c <= 122) ||
		    c == 45 || c == 95 || c == 46 || c == 126) {
			out += ch;
		} else {
			out += sprintf('%%%02X', c);
		}
	}
	return out;
}

function encode_form(pairs) {
	let out = [];
	for (let i = 0; i < length(pairs); i++)
		push(out, urlencode(pairs[i][0]) + '=' + urlencode(pairs[i][1]));
	return join('&', out);
}

function html_unescape(s) {
	let t = s;
	t = replace(t, /&quot;/g, '"');
	t = replace(t, /&#39;/g, "'");
	t = replace(t, /&apos;/g, "'");
	t = replace(t, /&lt;/g, '<');
	t = replace(t, /&gt;/g, '>');
	t = replace(t, /&amp;/g, '&');
	return t;
}

function get_attr(tag, name) {
	let low = lc(tag);
	let from = 0;
	while (from < length(low)) {
		let i0 = index(substr(low, from), name);
		if (i0 < 0)
			return null;
		let i = from + i0;
		let before = (i == 0) ? ' ' : substr(low, i - 1, 1);
		let afterIdx = i + length(name);
		let after = (afterIdx >= length(low)) ? ' ' : substr(low, afterIdx, 1);
		if (match(before, /[a-z0-9_-]/) || match(after, /[a-z0-9_-]/)) {
			from = afterIdx;
			continue;
		}
		let j = afterIdx;
		while (j < length(low) && match(substr(low, j, 1), /[ \t\r\n]/))
			j++;
		if (substr(low, j, 1) != '=') {
			from = afterIdx;
			continue;
		}
		j++;
		while (j < length(low) && match(substr(low, j, 1), /[ \t\r\n]/))
			j++;
		let q = substr(low, j, 1);
		if (q == '"' || q == "'") {
			let end = index(substr(low, j + 1), q);
			if (end < 0)
				return null;
			return html_unescape(substr(tag, j + 1, end));
		}
		let k = j;
		while (k < length(low) && !match(substr(low, k, 1), /[ \t\r\n>]/))
			k++;
		return html_unescape(substr(tag, j, k - j));
	}
	return null;
}

function url_join(base, rel) {
	rel = trim(rel || '');
	if (!length(rel))
		return base;
	if (match(rel, /^https?:\/\//))
		return rel;
	let bm = match(base, /^(https?:\/\/[^\/]+)(.*)$/);
	if (!bm)
		return rel;
	let origin = bm[1];
	let path = bm[2] || '';
	if (substr(rel, 0, 1) == '/')
		return origin + rel;
	let q = index(path, '?');
	if (q >= 0)
		path = substr(path, 0, q);
	let slash = 0;
	for (let i = 0; i < length(path); i++)
		if (substr(path, i, 1) == '/')
			slash = i;
	let dir = (slash > 0) ? substr(path, 0, slash + 1) : '/';
	return origin + dir + rel;
}

function parse_forms(body, base_url) {
	let forms = [];
	let low = lc(body);
	let pos = 0;
	while (pos < length(body)) {
		let sub = substr(low, pos);
		let s0 = index(sub, '<form');
		if (s0 < 0)
			break;
		let s = pos + s0;
		let gt = index(substr(low, s), '>');
		if (gt < 0)
			break;
		gt = s + gt;
		let tag = substr(body, s, gt - s + 1);
		let action = get_attr(tag, 'action') || '';
		let method = lc(get_attr(tag, 'method') || 'get');
		let rest = substr(low, gt + 1);
		let e0 = index(rest, '</form');
		let end = (e0 >= 0) ? (gt + 1 + e0) : length(body);
		let seg = substr(body, gt + 1, end - gt - 1);
		let lowseg = lc(seg);
		let fields = [];
		let ipos = 0;
		while (ipos < length(seg)) {
			let si0 = index(substr(lowseg, ipos), '<input');
			if (si0 < 0)
				break;
			let is = ipos + si0;
			let igt0 = index(substr(seg, is), '>');
			if (igt0 < 0)
				break;
			let igt = is + igt0;
			let itag = substr(seg, is, igt - is + 1);
			let name = get_attr(itag, 'name');
			if (name != null)
				push(fields, [name, get_attr(itag, 'value') || '']);
			ipos = igt + 1;
		}
		push(forms, { action: url_join(base_url, action), method: method, fields: fields });
		pos = end + 7;
	}
	return forms;
}

function parse_query_params(url) {
	let out = {};
	let q = index(url, '?');
	if (q < 0)
		return out;
	let qs = substr(url, q + 1);
	let parts = split(qs, '&');
	for (let p in parts) {
		let eq = index(p, '=');
		if (eq < 0)
			continue;
		out[substr(p, 0, eq)] = substr(p, eq + 1);
	}
	return out;
}

function http_request(opts) {
	let method = (opts.method || 'GET');
	let url = opts.url;
	let outfile = TMP_BODY;
	unlink(outfile);
	let cmd = 'curl -sS -L --max-redirs 6 --connect-timeout 6 --max-time 20 --noproxy "*" -A ' + shq(USER_AGENT);
	cmd += ' -o ' + shq(outfile) + " -w '%{http_code} %{url_effective}'";
	if (opts.cookie_jar)
		cmd += ' -c ' + shq(TMP_JAR) + ' -b ' + shq(TMP_JAR);
	if (opts.headers) {
		for (let h in opts.headers)
			cmd += ' -H ' + shq(h);
	}
	if (opts.cookie)
		cmd += ' -H ' + shq('Cookie: ' + opts.cookie);
	if (opts.form != null) {
		let body = encode_form(opts.form);
		if (method == 'POST') {
			cmd += " -H 'Content-Type: application/x-www-form-urlencoded'";
			cmd += ' --data-raw ' + shq(body);
		} else {
			url += (index(url, '?') >= 0 ? '&' : '?') + body;
		}
	}
	cmd += ' ' + shq(url);
	let fd = popen(cmd, 'r');
	if (!fd)
		return { code: 0, url: url, body: '', error: '无法执行 curl' };
	let out = fd.read('all') || '';
	fd.close();
	let parts = split(trim(out), /[ \t\r\n]+/);
	let code = (length(parts) > 0 && match(parts[0], /^[0-9]+$/)) ? +parts[0] : 0;
	let final_url = (length(parts) > 1) ? parts[1] : url;
	let body = readfile(outfile) || '';
	unlink(outfile);
	return { code: code, url: final_url, body: body };
}

function json_escape(s) {
	let out = '';
	for (let i = 0; i < length(s); i++) {
		let ch = substr(s, i, 1);
		let c = ord(s, i);
		if (ch == '"')
			out += '\\"';
		else if (ch == '\\')
			out += '\\\\';
		else if (c == 10)
			out += '\\n';
		else if (c == 13)
			out += '\\r';
		else if (c == 9)
			out += '\\t';
		else if (c < 32)
			out += sprintf('\\u%04x', c);
		else
			out += ch;
	}
	return out;
}

function normalize_mac(mac) {
	let hex = replace(mac || '', /[^0-9A-Fa-f]/g, '');
	if (length(hex) != 12)
		return uc(trim(mac || ''));
	hex = uc(hex);
	let out = [];
	for (let i = 0; i < 12; i += 2)
		push(out, substr(hex, i, 2));
	return join(':', out);
}

function rand8() {
	let u = readfile('/proc/sys/kernel/random/uuid') || '';
	let digits = replace(u, /[^0-9]/g, '');
	if (length(digits) < 8) {
		let n = sprintf('%08d', (time() * 7919 + 1234567) % 100000000);
		return n;
	}
	return substr(digits, 0, 8);
}

function build_authenticator(cfg, encrytoken) {
	let plain = '{"Randon":"' + rand8() +
		'","EncryToken":"' + json_escape(encrytoken) +
		'","UserID":"' + json_escape(cfg.userid) +
		'","SN":"' + json_escape(cfg.sn) +
		'","MAC":"' + json_escape(cfg.mac) +
		'","MagicCode":"CTC","UpdateTime":"' + FIXED_UPDATE_TIME + '"}';
	// Feed plaintext via stdin pipe so credentials never appear in argv/cmdline
	// or on disk; only the temporary AES-128 ciphertext touches TMP_AES_OUT
	// (under umask 077) and is unlinked immediately after reading.
	unlink(TMP_AES_OUT);
	let cmd = 'openssl enc -aes-128-ecb -K ' + TMP_AES_KEY +
		' -nosalt -out ' + shq(TMP_AES_OUT) + ' 2>/dev/null';
	let fd = popen(cmd, 'w');
	if (!fd)
		die('无法执行 openssl 加密');
	fd.write(plain);
	let rc = fd.close();
	let raw = readfile(TMP_AES_OUT);
	unlink(TMP_AES_OUT);
	if (rc != 0 || raw == null || !length(raw))
		die('AES authenticator 加密失败');
	let out = '';
	for (let i = 0; i < length(raw); i++)
		out += sprintf('%02x', ord(raw, i));
	return out;
}

function parse_ottauth_channels(text) {
	let out = [];
	let ms = match(text, /ChannelID="([^"]*)"[^,]*,UserChannelID="([^"]*)"[^,]*,ChannelURL="([^"]*)"[^,]*,TimeShift="([^"]*)"[^,]*,ChannelSDP="rtsp:\/\/[^"]*\/SHDXFH_live\/([0-9]+)"[^,]*,TimeShiftURL="(rtsp:\/\/[^"]*)"/g);
	if (!ms)
		return out;
	for (let m in ms) {
		push(out, {
			channel_id: m[1],
			user_channel_id: m[2],
			igmp: html_unescape(m[3]),
			ts: m[4] == '1',
			pid: m[5],
			timeshift_url: html_unescape(m[6])
		});
	}
	return out;
}

function ends_with(s, suf) {
	if (length(s) < length(suf))
		return false;
	return substr(s, length(s) - length(suf)) == suf;
}

function pid_match(long_pid, num) {
	if (!length(num) || !ends_with(long_pid, num))
		return false;
	if (length(long_pid) == length(num))
		return true;
	return substr(long_pid, length(long_pid) - length(num) - 1, 1) == '0';
}

function pid_from_code(code) {
	let m = match(code || '', /CHAN\/([^@]+)@/);
	return m ? m[1] : '';
}

function short_pid(long_pid) {
	let s = long_pid;
	if (length(s) > 8)
		s = substr(s, length(s) - 8);
	let n = 0;
	let ok = true;
	let any = false;
	for (let i = 0; i < length(s); i++) {
		let c = ord(s, i);
		if (c < 48 || c > 57) { ok = false; break; }
		n = n * 10 + (c - 48);
		any = true;
	}
	if (!ok || !any)
		return long_pid;
	return '' + n;
}

function convert_igmp_url(url) {
	let m = match(url || '', /^(igmp|rtp):\/\/(@)?([0-9]+\.[0-9]+\.[0-9]+\.[0-9]+):([0-9]+)/);
	if (!m)
		return '';
	return m[3] + ':' + m[4];
}

function fetch_epg(cfg) {
	unlink(TMP_JAR);
	let auth_host = trim(cfg.auth_host || '222.68.208.73:7001');
	let auth_base = 'http://' + auth_host;
	let jar = true;

	let q1 = 'Action=Login&UserID=' + urlencode(cfg.userid) +
		'&SN=' + urlencode(cfg.sn) +
		'&Type=iptv4k&Mode=MENU.SMG-4K&FCCSupport=1';
	let u1 = auth_base + '/iptv3a/4kLogAuth.do?' + q1;
	let r = http_request({ method: 'GET', url: u1, cookie_jar: true });
	if (r.code != 200)
		die(sprintf('pre4kLogAuth HTTP %d', r.code));

	let forms = parse_forms(r.body, r.url);
	if (length(forms) == 0)
		die('pre4kLogAuth 未返回表单');
	let f1 = forms[0];
	let f1_method = (f1.method == 'post') ? 'POST' : 'GET';
	r = http_request({
		method: f1_method, url: f1.action, form: f1.fields, cookie_jar: true,
		headers: [ 'Referer: ' + u1, 'Origin: ' + auth_base ]
	});
	if (r.code != 200)
		die(sprintf('r4kLogAuth HTTP %d', r.code));

	let text = r.body;
	let et = match(text, /var\s+encrytoken\s*=\s*["']([^"']*)["']/);
	if (!et || !length(et[1]))
		die('未取到 encrytoken');
	let encrytoken = et[1];
	forms = parse_forms(text, r.url);
	if (length(forms) == 0)
		die('r4kLogAuth 未返回 ottauth 表单');
	let f2 = forms[0];
	let f2_auth = build_authenticator(cfg, encrytoken);
	let f2_fields = [];
	let f2_has_auth = false;
	for (let kv in f2.fields) {
		if (kv[0] == 'authenticator') {
			push(f2_fields, [ 'authenticator', f2_auth ]);
			f2_has_auth = true;
		} else {
			push(f2_fields, kv);
		}
	}
	if (!f2_has_auth)
		push(f2_fields, [ 'authenticator', f2_auth ]);
	let ottauth_url = f2.action;
	let om = match(ottauth_url, /^(https?:\/\/[^\/]+)/);
	let ot_origin = om ? om[1] : auth_base;
	let f2_method = (f2.method == 'post') ? 'POST' : 'GET';
	r = http_request({
		method: f2_method, url: ottauth_url, form: f2_fields, cookie_jar: true,
		headers: [ 'Referer: ' + auth_base + '/iptv3a/4kLogAuth.do', 'Origin: ' + ot_origin ]
	});
	if (r.code != 200)
		die(sprintf('ottauth HTTP %d', r.code));

	text = r.body;
	let ut = match(text, /var\s+usertoken\s*=\s*["']([^"']*)["']/);
	if (!ut || !length(ut[1]))
		die('ottauth 失败（未返回 usertoken）');
	let raw = parse_ottauth_channels(text);
	if (length(raw) == 0)
		die('ottauth 响应未解析到 channelArray');

	forms = parse_forms(text, r.url);
	let epgform = null;
	for (let x in forms) {
		if (index(x.action, 'index.jsp') >= 0) {
			epgform = x;
			break;
		}
	}
	if (!epgform)
		die('未找到 EPG index.jsp 表单');
	let epg_method = (epgform.method == 'post') ? 'POST' : 'GET';
	let er = http_request({
		method: epg_method, url: epgform.action, form: epgform.fields,
		cookie_jar: true, headers: [ 'Referer: ' + ottauth_url ]
	});
	if (er.code != 200)
		die(sprintf('EPG index HTTP %d', er.code));

	let ltm = match(er.body, /top\.document\.location\s*=\s*["']([^"']+)["']/);
	if (ltm && length(ltm[1])) {
		let lb = url_join(er.url, html_unescape(ltm[1]));
		er = http_request({ method: 'GET', url: lb, cookie_jar: true, headers: [ 'Referer: ' + er.url ] });
		if (er.code != 200)
			die(sprintf('EPG loadbalance HTTP %d', er.code));
	}

	forms = parse_forms(er.body, er.url);
	let pa = null;
	for (let x in forms) {
		if (index(x.action, 'portalauth') >= 0) {
			pa = x;
			break;
		}
	}
	if (!pa)
		die('未找到 portalauth 表单');
	let pa_method = (pa.method == 'post') ? 'POST' : 'GET';
	let pr = http_request({
		method: pa_method, url: pa.action, form: pa.fields,
		cookie_jar: true, headers: [ 'Referer: ' + er.url ]
	});
	if (pr.code != 200)
		die(sprintf('funcportalauth HTTP %d', pr.code));

	let cfgmap = {};
	let jsm = match(pr.body, /jsSetConfig\(\s*["'](\w+)["']\s*,\s*["']([^"']*)["']\s*\)/g);
	if (jsm) {
		for (let m in jsm)
			cfgmap[m[1]] = m[2];
	}
	let session_id = cfgmap.SessionID || '';
	let framecode = cfgmap.framecode || '';
	let ip_port = cfgmap.IpPort || '';
	if (!length(framecode) || !length(ip_port))
		die('未取到 SessionID/framecode/IpPort');
	let epg_host = 'http://' + ip_port + '/iptvepg/' + framecode;
	let cookie = 'JSESSIONID=' + session_id;

	let por = http_request({
		method: 'GET', url: epg_host + '/portal.jsp', cookie: cookie,
		headers: [ 'Referer: ' + er.url ]
	});
	if (por.code < 200 || por.code >= 400)
		die(sprintf('portal.jsp HTTP %d', por.code));

	let ar = http_request({
		method: 'GET', url: epg_host + '/service/auth/AuthByAjax.jsp?action=auth', cookie: cookie,
		headers: [ 'Referer: ' + epg_host + '/portal.jsp' ]
	});
	let bims = '';
	if (ar.code == 200) {
		try {
			let aj = json(trim(ar.body));
			if (type(aj) == 'object' && aj.bimsUserToken)
				bims = '' + aj.bimsUserToken;
		} catch (e) {}
	}
	if (length(bims))
		cookie += '; bims_user_token=' + bims;

	let cr = http_request({
		method: 'POST', url: epg_host + '/function/ajax/epg7getChannelByAjax.jsp',
		form: [ [ 'action', 'getChannelList' ], [ 'cateID', '000406' ] ],
		cookie: cookie, headers: [ 'Referer: ' + epg_host + '/portal.jsp' ]
	});
	if (cr.code != 200)
		die(sprintf('epg7getChannelByAjax HTTP %d', cr.code));
	let epg_channels = [];
	try {
		let cj = json(trim(cr.body));
		if (type(cj) == 'object' && type(cj.data) == 'array')
			epg_channels = cj.data;
	} catch (e) {
		die('EPG 频道接口返回非 JSON');
	}
	if (length(epg_channels) == 0)
		die('EPG 频道接口返回空频道表');

	let merged = [];
	let seen = {};
	for (let ch in epg_channels) {
		let num = pid_from_code(ch.code || '');
		if (!length(num))
			continue;
		let base = null;
		for (let b in raw) {
			if (pid_match(b.pid, num)) {
				base = b;
				break;
			}
		}
		if (base == null)
			continue;
		seen[base.pid] = true;
		let name = trim(ch.name || '');
		if (!length(name))
			name = '频道 ' + short_pid(base.pid);
		push(merged, {
			no: +((ch.mixNo != null && match('' + ch.mixNo, /^[0-9]+$/)) ? ch.mixNo : 0),
			name: name,
			pid: num,
			id: (ch.ID != null) ? ('' + ch.ID) : '',
			igmp: base.igmp
		});
	}
	let extra_no = 9000;
	for (let b in raw) {
		if (seen[b.pid])
			continue;
		let short = short_pid(b.pid);
		let name = PID_NAMES[short] || ('频道 ' + short);
		push(merged, {
			no: extra_no++,
			name: name,
			pid: b.pid,
			id: b.channel_id || b.pid,
			igmp: b.igmp
		});
	}
	return {
		channels: merged,
		raw_count: length(raw),
		epg_host: ip_port,
		framecode: framecode
	};
}

function get_router_ip() {
	let c = cursor();
	let v = c.get('network', 'lan', 'ipaddr') || '192.168.1.1';
	if (type(v) == 'array')
		v = v[0] || '192.168.1.1';
	return split('' + v, '/')[0] || '192.168.1.1';
}

function get_msd_port() {
	let c = cursor();
	let p = c.get('zte_msd', 'main', 'port');
	p = (p != null && match('' + p, /^[0-9]+$/)) ? +p : 4022;
	return p;
}

function write_status(st) {
	writefile(STATUS_PATH + '.tmp', sprintf('%J', st));
	rename(STATUS_PATH + '.tmp', STATUS_PATH);
}

function old_status() {
	let old = {};
	let raw = readfile(STATUS_PATH);
	if (raw) {
		try {
			let j = json(raw);
			if (type(j) == 'object')
				old = j;
		} catch (e) {}
	}
	return old;
}

function set_error(msg) {
	let old = old_status();
	let now = time();
	let st = {
		ok: false,
		last_attempt: now,
		last_success: old.last_success || 0,
		last_error: '' + msg,
		channel_count: old.channel_count || 0,
		m3u_path: M3U_PATH,
		m3u_url: 'http://' + get_router_ip() + ':' + get_msd_port() + '/playlist.m3u',
		epg_host: old.epg_host || '',
		framecode: old.framecode || ''
	};
	write_status(st);
	return 1;
}

function write_m3u(merged, router_ip, port) {
	let lines = [ '#EXTM3U' ];
	let count = 0;
	for (let ch in merged) {
		let target = convert_igmp_url(ch.igmp);
		if (!length(target))
			continue;
		let name = replace(ch.name || '', /[\r\n]+/g, ' ');
		name = replace(name, /"/g, "'");
		name = trim(name);
		if (!length(name))
			name = '频道';
		let id = replace('' + (ch.id || ch.pid || ''), /"/g, "'");
		let no = (ch.no && ch.no > 0) ? ch.no : (count + 1);
		push(lines, '#EXTINF:-1 tvg-id="' + id + '" tvg-chno="' + no + '" tvg-name="' + name + '" group-title="IPTV",' + name);
		push(lines, 'http://' + router_ip + ':' + port + '/rtp/' + target);
		count++;
	}
	if (count == 0)
		die('没有可用的组播频道地址');
	writefile(M3U_PATH + '.tmp', join('\n', lines) + '\n');
	rename(M3U_PATH + '.tmp', M3U_PATH);
	return count;
}

function cmd_fetch() {
	if (stat(WORKDIR) == null)
		mkdir(WORKDIR, 0755);
	let c = cursor();
	let s = c.get_all('zte_msd', 'main') || {};
	let cfg = {
		userid: trim('' + (s.playlist_userid ?? '')),
		sn: trim('' + (s.playlist_sn ?? '')),
		mac: trim('' + (s.playlist_mac ?? '')),
		auth_host: trim('' + (s.playlist_auth_host ?? '222.68.208.73:7001'))
	};
	try {
		if (!length(cfg.userid) || !length(cfg.sn) || !length(cfg.mac))
			die('缺少机顶盒 UserID / SN / MAC 配置');
		cfg.mac = normalize_mac(cfg.mac);
		let res = fetch_epg(cfg);
		let router_ip = get_router_ip();
		let port = get_msd_port();
		let count = write_m3u(res.channels, router_ip, port);
		let now = time();
		let old = old_status();
		let st = {
			ok: true,
			last_attempt: now,
			last_success: now,
			last_error: '',
			channel_count: count,
			raw_channel_count: res.raw_count,
			m3u_path: M3U_PATH,
			m3u_url: 'http://' + router_ip + ':' + port + '/playlist.m3u',
			epg_host: res.epg_host,
			framecode: res.framecode,
			prev_success: old.last_success || 0
		};
		write_status(st);
		unlink(TMP_JAR);
		print(sprintf('%d channels, %s\n', count, st.m3u_url));
		return 0;
	} catch (e) {
		unlink(TMP_JAR);
		let msg = (type(e) == 'string') ? e : ('' + e);
		return set_error(msg);
	}
}

function cmd_status() {
	let raw = readfile(STATUS_PATH);
	if (raw && length(trim(raw))) {
		print(raw);
		if (!match(raw, /\n$/))
			print('\n');
		return 0;
	}
	print('{"ok":false,"channel_count":0,"last_error":"尚未拉取","m3u_url":"http://' + get_router_ip() + ':' + get_msd_port() + '/playlist.m3u"}\n');
	return 0;
}

function cmd_error() {
	let old = old_status();
	print(old.last_error || '');
	return 0;
}

let cmd = (length(ARGV) > 0) ? ARGV[0] : 'fetch';
if (cmd == 'fetch')
	exit(cmd_fetch());
else if (cmd == 'status')
	exit(cmd_status());
else if (cmd == 'last-error')
	exit(cmd_error());
else if (cmd == 'set-error')
	exit(set_error((length(ARGV) > 1) ? ARGV[1] : '播放列表拉取失败'));
else {
	print('Usage: zte-iptv-playlist.uc {fetch|status|last-error|set-error <msg>}\n');
	exit(2);
}
