'use strict';
'require baseclass';
'require rpc';
'require uci';
'require ui';
'require fs';
'require request';

var callStatus = rpc.declare({
	object: 'luci.prism',
	method: 'status',
	expect: { '': {} }
});

var callListProfiles = rpc.declare({
	object: 'luci.prism',
	method: 'list_profiles',
	expect: { '': {} }
});

var callNetHints = rpc.declare({
	object: 'luci.prism',
	method: 'net_hints',
	expect: { '': {} }
});

var callAction = rpc.declare({
	object: 'luci.prism',
	method: 'action',
	params: [ 'name', 'arg', 'proxy' ],
	expect: { '': {} }
});

var callGetProfile = rpc.declare({
	object: 'luci.prism',
	method: 'get_profile',
	params: [ 'path' ],
	expect: { '': {} }
});

var callSaveProfile = rpc.declare({
	object: 'luci.prism',
	method: 'save_profile',
	params: [ 'path', 'content', 'reload' ],
	expect: { '': {} }
});

var callDeleteProfile = rpc.declare({
	object: 'luci.prism',
	method: 'delete_profile',
	params: [ 'path' ],
	expect: { '': {} }
});

var callApplyStagedProfile = rpc.declare({
	object: 'luci.prism',
	method: 'apply_staged_profile',
	params: [ 'path', 'reload' ],
	expect: { '': {} }
});

var callValidateProfile = rpc.declare({
	object: 'luci.prism',
	method: 'validate_profile',
	params: [ 'path', 'staged', 'content' ],
	expect: { '': {} }
});

var callCheckUpdate = rpc.declare({
	object: 'luci.prism',
	method: 'check_update',
	params: [ 'repo', 'channel', 'proxy', 'core_type' ],
	expect: { '': {} }
});

var callDownloadCore = rpc.declare({
	object: 'luci.prism',
	method: 'download_core',
	params: [ 'restart', 'repo', 'channel', 'proxy', 'core_type' ],
	expect: { '': {} }
});

var callDownloadCoreStart = rpc.declare({
	object: 'luci.prism',
	method: 'download_core_start',
	params: [ 'restart', 'repo', 'channel', 'proxy', 'core_type' ],
	expect: { '': {} }
});

var callDownloadCoreStatus = rpc.declare({
	object: 'luci.prism',
	method: 'download_core_status',
	expect: { '': {} }
});

var callInstallCore = rpc.declare({
	object: 'luci.prism',
	method: 'install_core',
	params: [ 'orig_name', 'restart', 'core_type' ],
	expect: { '': {} }
});

var callLogs = rpc.declare({
	object: 'luci.prism',
	method: 'logs',
	params: [ 'lines' ],
	expect: { '': {} }
});

var callDiag = rpc.declare({
	object: 'luci.prism',
	method: 'diag',
	expect: { '': {} }
});

function mkUrl(proto, hostParts, path) {
	return proto + '://' + hostParts.join('.') + path;
}

var GEOIP_PRESETS = [
	[ mkUrl('https', [ 'testingcf', 'jsdelivr', 'net' ], '/gh/MetaCubeX/meta-rules-dat@release/geoip-lite.metadb'), 'MetaCubeX geoip-lite.metadb（精简推荐 ~130 KiB，CDN）' ],
	[ mkUrl('https', [ 'github', 'com' ], '/MetaCubeX/meta-rules-dat/releases/download/latest/geoip-lite.metadb'), 'MetaCubeX geoip-lite.metadb（精简版，GitHub 原源）' ],
	[ mkUrl('https', [ 'testingcf', 'jsdelivr', 'net' ], '/gh/MetaCubeX/meta-rules-dat@release/geoip.metadb'), 'MetaCubeX geoip.metadb（完整版 MetaDB，CDN）' ],
	[ mkUrl('https', [ 'testingcf', 'jsdelivr', 'net' ], '/gh/Loyalsoldier/geoip@release/Country-only-cn-private.mmdb'), 'Loyalsoldier Country-only-cn-private.mmdb（超精简纯区域库）' ]
];

var GEOSITE_PRESETS = [
	[ mkUrl('https', [ 'testingcf', 'jsdelivr', 'net' ], '/gh/MetaCubeX/meta-rules-dat@release/geosite.dat'), 'MetaCubeX geosite.dat（标准域名规则集，CDN）' ],
	[ mkUrl('https', [ 'github', 'com' ], '/MetaCubeX/meta-rules-dat/releases/download/latest/geosite.dat'), 'MetaCubeX geosite.dat（GitHub 原源）' ]
];

var MRS_GEOSITE_PRESETS = [
	[ mkUrl('https', [ 'testingcf', 'jsdelivr', 'net' ], '/gh/MetaCubeX/meta-rules-dat@meta/geo/geosite/cn.mrs'), 'MetaCubeX geosite-cn.mrs（Mihomo 二进制 CN 域名集 ~60 KiB，CDN）' ],
	[ mkUrl('https', [ 'raw', 'githubusercontent', 'com' ], '/MetaCubeX/meta-rules-dat/meta/geo/geosite/cn.mrs'), 'MetaCubeX geosite-cn.mrs（GitHub Raw 原源）' ]
];

var SRS_GEOIP_PRESETS = [
	[ mkUrl('https', [ 'testingcf', 'jsdelivr', 'net' ], '/gh/SagerNet/sing-geoip@rule-set/geoip-cn.srs'), 'SagerNet geoip-cn.srs（sing-box 二进制 IP 规则集，CDN）' ],
	[ mkUrl('https', [ 'raw', 'githubusercontent', 'com' ], '/SagerNet/sing-geoip/rule-set/geoip-cn.srs'), 'SagerNet geoip-cn.srs（GitHub Raw 原源）' ]
];

var SRS_GEOSITE_PRESETS = [
	[ mkUrl('https', [ 'testingcf', 'jsdelivr', 'net' ], '/gh/SagerNet/sing-geosite@rule-set/geosite-cn.srs'), 'SagerNet geosite-cn.srs（sing-box 二进制域名规则集，CDN）' ],
	[ mkUrl('https', [ 'raw', 'githubusercontent', 'com' ], '/SagerNet/sing-geosite/rule-set/geosite-cn.srs'), 'SagerNet geosite-cn.srs（GitHub Raw 原源）' ]
];

var CHN4_PRESETS = [
	[ mkUrl('https', [ 'testingcf', 'jsdelivr', 'net' ], '/gh/mayaxcn/china-ip-list@master/chnroute.txt'), 'mayaxcn IPv4 聚合路由表（默认 CDN）' ],
	[ mkUrl('https', [ 'raw', 'githubusercontent', 'com' ], '/mayaxcn/china-ip-list/master/chnroute.txt'), 'mayaxcn IPv4 聚合路由表（GitHub Raw）' ]
];

var CHN6_PRESETS = [
	[ mkUrl('https', [ 'testingcf', 'jsdelivr', 'net' ], '/gh/mayaxcn/china-ip-list@master/chnroute_v6.txt'), 'mayaxcn IPv6 聚合前缀表（默认 CDN）' ],
	[ mkUrl('https', [ 'raw', 'githubusercontent', 'com' ], '/mayaxcn/china-ip-list/master/chnroute_v6.txt'), 'mayaxcn IPv6 聚合前缀表（GitHub Raw）' ]
];

function parseKvLine(raw) {
	var res = {};
	if (!raw)
		return res;
	raw.split(/\s+/).forEach(function(tok) {
		var eq = tok.indexOf('=');
		if (eq > 0)
			res[tok.substring(0, eq)] = tok.substring(eq + 1);
	});
	return res;
}

function formatBytes(bytes) {
	var n = Number(bytes || 0);
	if (!isFinite(n) || n <= 0)
		return '0 B';
	var units = [ 'B', 'KiB', 'MiB', 'GiB', 'TiB' ];
	var idx = 0;
	while (n >= 1024 && idx < units.length - 1) {
		n /= 1024;
		idx++;
	}
	return (idx === 0 ? String(n) : n.toFixed(2)) + ' ' + units[idx];
}

function badge(tone, text) {
	var cls = 'label';
	if (tone === 'success' || tone === 'ok')
		cls = 'label success';
	else if (tone === 'warning' || tone === 'warn')
		cls = 'label warning';
	else if (tone === 'danger' || tone === 'bad')
		cls = 'label danger';
	else if (tone === 'notice' || tone === 'info')
		cls = 'label notice';
	return E('span', {
		'class': cls,
		'style': 'margin-right:6px;display:inline-block;'
	}, text);
}

function buildDashboardUrl(ctrlPort, ctrlSecret) {
	var host = window.location.hostname || '192.168.1.1';
	var hostPart = (host.indexOf(':') !== -1 && host.charAt(0) !== '[') ? ('[' + host + ']') : host;
	var port = String(ctrlPort || '9090');
	var query = '?hostname=' + encodeURIComponent(host) + '&port=' + encodeURIComponent(port) +
		(ctrlSecret ? ('&secret=' + encodeURIComponent(ctrlSecret)) : '');
	return 'http://' + hostPart + ':' + port + '/ui/' + query;
}

function showBusyModal(title, text) {
	ui.showModal(title || _('正在处理'), [
		E('p', { 'class': 'spinning' }, text || _('正在执行操作，请稍候…'))
	], 'cbi-modal');
}

function showResultModal(title, isOk, detail, onClose) {
	var bodyNodes = [
		E('p', { 'style': 'margin-bottom:8px;' }, [
			badge(isOk ? 'success' : 'danger', isOk ? _('操作完成') : _('执行失败'))
		])
	];
	if (typeof detail === 'string') {
		bodyNodes.push(E('p', { 'style': 'line-height:1.6;word-break:break-word;' }, detail));
	} else if (detail) {
		bodyNodes.push(detail);
	}
	bodyNodes.push(E('div', { 'class': 'button-row' }, [
		E('button', {
			'type': 'button',
			'class': 'btn cbi-button ' + (isOk ? 'cbi-button-positive' : 'cbi-button-neutral'),
			'click': function() {
				ui.hideModal();
				if (typeof onClose === 'function')
					onClose();
			}
		}, _('确定'))
	]));
	ui.showModal(title || (isOk ? _('操作成功') : _('操作失败')), bodyNodes, 'cbi-modal');
}

function showConfirmModal(title, message, confirmText, onConfirm) {
	ui.showModal(title || _('操作确认'), [
		E('p', { 'style': 'line-height:1.6;' }, message),
		E('div', { 'class': 'button-row' }, [
			E('button', {
				'type': 'button',
				'class': 'btn cbi-button cbi-button-neutral',
				'click': ui.hideModal
			}, _('取消')),
			E('button', {
				'type': 'button',
				'class': 'btn cbi-button cbi-button-negative',
				'click': function() {
					ui.hideModal();
					if (typeof onConfirm === 'function')
						onConfirm();
				}
			}, confirmText || _('确认'))
		])
	], 'cbi-modal');
}

function savePendingFormToUci(mapObj) {
	var p = mapObj ? mapObj.save(null, true) : Promise.resolve();
	return Promise.resolve(p).then(function() {
		return uci.save();
	}).then(function() {
		return L.resolveDefault(uci.apply(), null);
	}).then(function() {
		if (ui.changes && typeof ui.changes.setIndicator === 'function')
			ui.changes.setIndicator(0);
	}).catch(function() {});
}

function loadProfileText(profilePath) {
	return callGetProfile(profilePath || '').then(function(p) {
		if (p && p.use_direct && p.path) {
			return fs.read_direct(p.path, 'text').then(function(txt) {
				return { ok: true, path: p.path, content: txt || '' };
			});
		}
		return p || { content: '' };
	}).catch(function() {
		if (!profilePath)
			return { content: '' };
		return fs.read_direct(profilePath, 'text').then(function(txt) {
			return { ok: true, path: profilePath, content: txt || '' };
		}).catch(function() {
			return { content: '' };
		});
	});
}

function stageAndSaveProfileText(targetPath, profileContent, reloadAfter) {
	var data = new FormData();
	var blob = new Blob([ profileContent || '' ], { type: 'text/plain' });
	data.append('sessionid', rpc.getSessionID());
	data.append('filename', '/tmp/prism_profile_stage.yaml');
	data.append('filedata', blob, 'profile.txt');

	return request.post(L.env.cgi_base + '/cgi-upload', data, { timeout: 0 }).then(function(res) {
		var reply = null;
		try { reply = res.json(); } catch (e) {}
		if (reply && reply.failure)
			throw new Error(reply.message || reply.failure);
		return callApplyStagedProfile(targetPath || '', !!reloadAfter);
	}).catch(function(err) {
		if ((profileContent || '').length < 65536)
			return callSaveProfile(targetPath || '', profileContent || '', !!reloadAfter);
		throw err;
	});
}

function stageAndValidateProfileText(targetPath, profileContent) {
	if (!profileContent || !String(profileContent).trim())
		return callValidateProfile(targetPath || '', false, null);

	var data = new FormData();
	var blob = new Blob([ profileContent ], { type: 'text/plain' });
	data.append('sessionid', rpc.getSessionID());
	data.append('filename', '/tmp/prism_profile_stage.yaml');
	data.append('filedata', blob, 'profile.txt');

	return request.post(L.env.cgi_base + '/cgi-upload', data, { timeout: 0 }).then(function(res) {
		var reply = null;
		try { reply = res.json(); } catch (e) {}
		if (reply && reply.failure)
			throw new Error(reply.message || reply.failure);
		return callValidateProfile(targetPath || '', true, null);
	}).catch(function(err) {
		if (profileContent.length < 65536)
			return callValidateProfile(targetPath || '', false, profileContent);
		throw err;
	});
}

function validatePortOrProtoRangeOpt(section_id, value) {
	if (value == null || String(value).trim() === '')
		return true;
	var s = String(value).trim();
	var m = s.match(/^(?:(tcp|udp):)?(\d+)(?:-(\d+))?$/i);
	if (!m)
		return _('请输入有效的端口号或范围（如 443、8000-8080、udp:123 或 tcp:8000-8080）');
	var p1 = Number(m[2]);
	var p2 = m[3] != null ? Number(m[3]) : p1;
	if (!isFinite(p1) || !isFinite(p2) || p1 < 1 || p1 > 65535 || p2 < 1 || p2 > 65535 || p1 > p2)
		return _('端口数值须在 1 到 65535 之间，且区间起始端口不能大于结束端口');
	return true;
}

function validateHttpUrlOpt(section_id, value) {
	if (!value || String(value).trim() === '')
		return true;
	var s = String(value).trim();
	if (!/^https?:\/\/[^/?#\s\x00-\x1f\x7f'"\\$`;|<>][^\s\x00-\x1f\x7f'"\\$`;|<>]*$/.test(s))
		return _('请输入有效的 http:// 或 https:// 地址，且不得包含空格或特殊控制字符');
	if (typeof URL === 'function') {
		try {
			var parsed = new URL(s);
			if ((parsed.protocol !== 'http:' && parsed.protocol !== 'https:') || !parsed.hostname)
				return _('请输入有效的 http:// 或 https:// 地址，且不得包含空格或特殊控制字符');
		} catch (e) {
			return _('请输入有效的 http:// 或 https:// 地址，且不得包含空格或特殊控制字符');
		}
	}
	return true;
}

function isPrivateOrLoopbackIp(addr) {
	var s = String(addr || '').trim().toLowerCase();
	if (s.indexOf(':') !== -1) {
		if (s === '::' || s === '::1')
			return true;
		if (/^fe[89ab][0-9a-f]:/.test(s) || /^f[cd][0-9a-f]{2}:/.test(s))
			return true;
		return false;
	}
	var m = s.match(/^(\d+)\.(\d+)\.(\d+)\.(\d+)$/);
	if (!m)
		return false;
	var a = Number(m[1]), b = Number(m[2]);
	if (a === 0 || a === 10 || a === 127)
		return true;
	if (a === 192 && b === 168)
		return true;
	if (a === 172 && b >= 16 && b <= 31)
		return true;
	if (a === 169 && b === 254)
		return true;
	if (a === 100 && b >= 64 && b <= 127)
		return true;
	return false;
}

function validateAclCidrToken(raw, scope) {
	var tok = String(raw || '').trim();
	if (!tok)
		return _('IP 或 CIDR 地址不能为空');
	if (/[\s'"\\$`;&|<>]/.test(tok))
		return _('地址中不能包含空格或特殊字符');

	var parts = tok.split('/');
	if (parts.length > 2)
		return _('CIDR 掩码格式不正确');

	var addr = parts[0];
	var pfx = parts.length === 2 ? parts[1] : null;

	if (addr.indexOf(':') !== -1) {
		if (!/^[0-9A-Fa-f:.]+$/.test(addr) || addr === '::')
			return _('请输入有效的 IPv6 地址或网段（不支持全零 ::/0）');
		if (pfx !== null) {
			if (!/^\d+$/.test(pfx) || Number(pfx) < 1 || Number(pfx) > 128)
				return _('IPv6 掩码长度须在 1 到 128 之间');
		}
		if (scope === 'wan' && isPrivateOrLoopbackIp(addr))
			return _('外网目标地址不能填写内网私有或回环 IPv6，若需匹配内网终端请切换为“内网 IP”');
		return true;
	}

	var oct = addr.split('.');
	if (oct.length !== 4)
		return _('请输入有效的 IPv4 或 IPv6 地址 / CIDR 网段');
	for (var i = 0; i < 4; i++) {
		if (!/^\d+$/.test(oct[i]) || Number(oct[i]) < 0 || Number(oct[i]) > 255)
			return _('IPv4 地址段数值须在 0 到 255 之间');
	}
	if (addr === '0.0.0.0')
		return _('不支持填写全零默认路由 0.0.0.0/0');
	if (pfx !== null) {
		if (!/^\d+$/.test(pfx) || Number(pfx) < 1 || Number(pfx) > 32)
			return _('IPv4 掩码长度须在 1 到 32 之间');
	}
	if (scope === 'wan' && isPrivateOrLoopbackIp(addr))
		return _('外网目标地址不能填写局域网私网或回环 IP，若需匹配内网设备请将地址类型切换为“内网 IP”');
	return true;
}

return baseclass.extend({
	GEOIP_PRESETS: GEOIP_PRESETS,
	GEOSITE_PRESETS: GEOSITE_PRESETS,
	MRS_GEOSITE_PRESETS: MRS_GEOSITE_PRESETS,
	SRS_GEOIP_PRESETS: SRS_GEOIP_PRESETS,
	SRS_GEOSITE_PRESETS: SRS_GEOSITE_PRESETS,
	CHN4_PRESETS: CHN4_PRESETS,
	CHN6_PRESETS: CHN6_PRESETS,
	status: callStatus,
	listProfiles: callListProfiles,
	netHints: callNetHints,
	action: callAction,
	getProfile: callGetProfile,
	saveProfile: callSaveProfile,
	deleteProfile: callDeleteProfile,
	applyStagedProfile: callApplyStagedProfile,
	validateProfile: callValidateProfile,
	checkUpdate: callCheckUpdate,
	downloadCore: callDownloadCore,
	downloadCoreStart: callDownloadCoreStart,
	downloadCoreStatus: callDownloadCoreStatus,
	installCore: callInstallCore,
	logs: callLogs,
	diag: callDiag,
	parseKvLine: parseKvLine,
	formatBytes: formatBytes,
	badge: badge,
	buildDashboardUrl: buildDashboardUrl,
	showBusyModal: showBusyModal,
	showResultModal: showResultModal,
	showConfirmModal: showConfirmModal,
	savePendingFormToUci: savePendingFormToUci,
	loadProfileText: loadProfileText,
	stageAndSaveProfileText: stageAndSaveProfileText,
	stageAndValidateProfileText: stageAndValidateProfileText,
	validatePortOrProtoRangeOpt: validatePortOrProtoRangeOpt,
	validateHttpUrlOpt: validateHttpUrlOpt,
	validateAclCidrToken: validateAclCidrToken
});
