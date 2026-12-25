'use strict';
'require view';
'require dom';
'require uci';
'require form';
'require prism.api as api';

function dportSummary(mode) {
	if (mode === 'common')
		return _('常用端口策略');
	if (mode === 'custom')
		return _('自定义受管端口');
	return _('全端口接管');
}

return view.extend({
	load: function() {
		return Promise.all([
			uci.load('prism'),
			api.status().catch(function() { return {}; })
		]);
	},

	render: function(res) {
		var latestSt = (res && res[1]) || {};
		var geoTableWrap = E('div', {});
		var m = null;

		var refreshStatusBox = function() {
			return api.status().then(function(nextSt) {
				if (nextSt) {
					latestSt = nextSt;
					dom.content(geoTableWrap, renderGeoTable(nextSt));
				}
				return nextSt;
			}).catch(function() { return latestSt; });
		};

		var runGeoUpdate = function(actName, actArg, busyTitle, busyDesc, formatSuccess) {
			api.showBusyModal(busyTitle, busyDesc);
			return api.savePendingFormToUci(m).then(function() {
				var proxy = uci.get('prism', 'config', 'github_proxy') || '';
				return api.action(actName, actArg || '', proxy);
			}).then(function(r) {
				return refreshStatusBox().then(function(stNow) {
					var ok = !!(r && r.ok !== false && !r.failed);
					var msg = ok
						? formatSuccess(r || {}, stNow || {})
						: ((r && (r.error || (r.failed ? (_('失败项：') + r.failed) : ''))) || _('下载或校验未通过，请检查自定义地址或网络连通性。'));
					api.showResultModal(ok ? (busyTitle + _('完成')) : (busyTitle + _('失败')), ok, msg);
				});
			}).catch(function(err) {
				api.showResultModal(_('更新请求异常'), false, String(err && err.message || err));
			});
		};

		var renderGeoTable = function(st) {
			st = st || {};
			var coreType = st.core_type || uci.get('prism', 'config', 'core_type') || 'mihomo';
			var isSingbox = (coreType === 'singbox');
			var hasGeoIp = !!(st.geodata_mmdb || st.geodata_geoip);
			var hasGeoSite = !!st.geodata_geosite;
			var hasMrsSite = !!st.mrs_geosite;
			var hasSrsIp = !!st.srs_geoip;
			var hasSrsSite = !!st.srs_geosite;
			var v4Cnt = Number(st.cn_v4_count || 0);
			var v6Cnt = Number(st.cn_v6_count || 0);
			var dpMode = st.dport_mode || uci.get('prism', 'config', 'dport_mode') || 'all';

			var syncBtns = [];
			if (isSingbox) {
				syncBtns.push(E('button', {
					'type': 'button',
					'class': 'btn cbi-button cbi-button-action',
					'click': function(ev) {
						ev.preventDefault();
						runGeoUpdate(
							'update_geodata',
							'srs',
							_('更新 sing-box 规则集'),
							_('正在同步 geoip-cn.srs 与 geosite-cn.srs 二进制规则集…'),
							function(r, sNow) {
								return _('sing-box 二进制规则集已就绪（当前地理库与规则集总占用 ') +
									api.formatBytes(sNow.geodata_bytes || 0) + _('）。');
							}
						);
					}
				}, _('更新 sing-box 规则集 (.srs)')));
			} else {
				syncBtns.push(E('button', {
					'type': 'button',
					'class': 'btn cbi-button cbi-button-action',
					'click': function(ev) {
						ev.preventDefault();
						runGeoUpdate(
							'update_geodata',
							'',
							_('更新精简地理库'),
							_('正在自动保存下方自定义地址并拉取精简 GeoIP 与 geosite-cn.mrs 规则集…'),
							function(r, sNow) {
								var mrsOk = (r.mrs_geosite_bytes || 0) > 0;
								return _('精简地理库已就绪（') + (r.geoip_file || 'geoip.metadb') +
									(mrsOk ? _(' + geosite-cn.mrs') : '') +
									_('，当前总占用 ') + api.formatBytes(sNow.geodata_bytes || r.geoip_bytes || 0) + _('）。');
							}
						);
					}
				}, _('更新精简 GeoIP + CN 规则集 (.mrs)')));
				syncBtns.push(E('button', {
					'type': 'button',
					'class': 'btn cbi-button cbi-button-neutral',
					'click': function(ev) {
						ev.preventDefault();
						runGeoUpdate(
							'update_geodata',
							'all',
							_('更新全量地理库'),
							_('正在同步 GeoIP 与 GeoSite 域名数据库，请稍候…'),
							function(r, sNow) {
								var upText = (typeof r.updated === 'number')
									? (r.updated + _(' 项地理库文件'))
									: (r.updated || 'GeoIP + GeoSite');
								return _('已同步更新：') + upText +
									_('（当前地理库占用 ') + api.formatBytes(sNow.geodata_bytes || 0) + _('）。');
							}
						);
					}
				}, _('更新 GeoIP + GeoSite')));
			}

			syncBtns.push(E('button', {
				'type': 'button',
				'class': 'btn cbi-button cbi-button-reload',
				'click': function(ev) {
					ev.preventDefault();
					runGeoUpdate(
						'update_chnroute',
						'both',
						_('更新区域地址表'),
						_('正在拉取区域 IPv4 与 IPv6 聚合路由表并热刷新内核集合…'),
						function(r, sNow) {
							return _('区域地址表更新完成：IPv4 共 ') + (r.v4_count || sNow.cn_v4_count || 0) +
								_(' 条，IPv6 共 ') + (r.v6_count || sNow.cn_v6_count || 0) + _(' 条。');
						}
					);
				}
			}, _('更新区域 IPv4 / IPv6 地址表')));

			return E('div', { 'class': 'cbi-section' }, [
				E('h3', {}, _('地理数据库与区域路由表状态')),
				E('table', { 'class': 'table' }, [
					E('tr', { 'class': 'tr' }, [
						E('td', { 'class': 'td left', 'width': '22%' }, E('strong', {},
							isSingbox ? _('规则集状态 (.srs)') : _('精简地理库状态'))),
						E('td', { 'class': 'td left' }, isSingbox ? [
							hasSrsIp
								? api.badge('success', 'geoip-cn.srs')
								: api.badge('neutral', _('geoip-cn.srs 按需远程缓存')),
							hasSrsSite
								? api.badge('success', 'geosite-cn.srs')
								: api.badge('neutral', _('geosite-cn.srs 按需远程缓存')),
							E('span', {}, _('本地持久化占用：') + api.formatBytes(st.geodata_bytes || 0))
						] : [
							hasGeoIp
								? api.badge('success', st.geodata_mmdb ? 'GeoIP (MetaDB/MMDB)' : 'GeoIP (DAT)')
								: api.badge('warning', _('GeoIP 未就绪')),
							hasGeoSite
								? api.badge('success', 'GeoSite (DAT)')
								: api.badge('neutral', _('GeoSite 按需可选')),
							hasMrsSite
								? api.badge('success', 'geosite-cn.mrs')
								: api.badge('neutral', _('geosite-cn.mrs 未下载')),
							E('span', {}, _('磁盘占用：') + api.formatBytes(st.geodata_bytes || 0))
						])
					]),
					E('tr', { 'class': 'tr' }, [
						E('td', { 'class': 'td left' }, E('strong', {}, _('区域直连地址集'))),
						E('td', { 'class': 'td left' }, [
							api.badge(v4Cnt > 0 ? 'success' : 'warning', _('IPv4 聚合段：') + v4Cnt + _(' 条')),
							api.badge(v6Cnt > 0 ? 'success' : 'neutral', _('IPv6 聚合段：') + v6Cnt + _(' 条')),
							api.badge('info', dportSummary(dpMode))
						])
					]),
					E('tr', { 'class': 'tr' }, [
						E('td', { 'class': 'td left' }, E('strong', {}, _('立即同步更新'))),
						E('td', { 'class': 'td left' }, E('div', { 'style': 'display:flex;flex-wrap:wrap;gap:6px;align-items:center;' }, syncBtns))
					])
				])
			]);
		};

		dom.content(geoTableWrap, renderGeoTable(latestSt));

		m = new form.Map('prism', _('路由与地理库设置'),
			_('配置区域地址内核直连、目标端口策略、自定义精简地理库 / .mrs / .srs 规则集地址源及分层 DNS 解析参数。'));

		var s = m.section(form.NamedSection, 'config', 'main', _('策略与数据源配置'));
		s.addremove = false;
		s.anonymous = true;

		s.tab('geodata', _('精简地理库与地址源'));
		s.tab('route', _('流量与目标端口策略'));
		s.tab('dns', _('DNS 解析与映射'));

		var o;

		/* Tab 1: Geodata & Custom URLs */
		o = s.taboption('geodata', form.Value, 'geoip_url', _('GeoIP 精简库地址 (Mihomo)'),
			_('供 Mihomo 内核使用（支持 .metadb / .mmdb / .dat，自动启用低内存加载器；留空使用内置精简源）。'));
		o.optional = true;
		api.GEOIP_PRESETS.forEach(function(pair) {
			o.value(pair[0], pair[1]);
		});
		o.placeholder = _('留空使用默认精简源，或填写自定义 HTTP/HTTPS 地址');
		o.validate = api.validateHttpUrlOpt;

		o = s.taboption('geodata', form.Value, 'geosite_url', _('GeoSite 规则库地址 (Mihomo)'),
			_('供 Mihomo 内核在规则引用 GEOSITE 时按需下载；留空使用默认源。'));
		o.optional = true;
		api.GEOSITE_PRESETS.forEach(function(pair) {
			o.value(pair[0], pair[1]);
		});
		o.placeholder = _('留空使用默认源，或填写自定义 geosite.dat 地址');
		o.validate = api.validateHttpUrlOpt;

		o = s.taboption('geodata', form.Value, 'mrs_geosite_url', _('GeoSite CN 规则集地址 (Mihomo .mrs)'),
			_('供 Mihomo 内核用于 CN DNS 分流加速（优先复用配置内 geosite-cn 规则集，其次自动挂载本地 geosite-cn.mrs，最后回退 GeoSite.dat）；留空使用默认 MetaCubeX 源。'));
		o.optional = true;
		api.MRS_GEOSITE_PRESETS.forEach(function(pair) {
			o.value(pair[0], pair[1]);
		});
		o.placeholder = _('留空使用默认 MetaCubeX geosite-cn.mrs 源');
		o.validate = api.validateHttpUrlOpt;

		o = s.taboption('geodata', form.Value, 'srs_geoip_url', _('GeoIP 规则集地址 (sing-box .srs)'),
			_('供 sing-box 内核加载 geoip-cn.srs 精简二进制规则集；已下载至本地时自动切换为本地文件零流量加载。'));
		o.optional = true;
		api.SRS_GEOIP_PRESETS.forEach(function(pair) {
			o.value(pair[0], pair[1]);
		});
		o.placeholder = _('留空使用默认 SagerNet geoip-cn.srs 源');
		o.validate = api.validateHttpUrlOpt;

		o = s.taboption('geodata', form.Value, 'srs_geosite_url', _('GeoSite 规则集地址 (sing-box .srs)'),
			_('供 sing-box 内核加载 geosite-cn.srs 精简二进制域名集；已下载至本地时自动切换为本地文件加载。'));
		o.optional = true;
		api.SRS_GEOSITE_PRESETS.forEach(function(pair) {
			o.value(pair[0], pair[1]);
		});
		o.placeholder = _('留空使用默认 SagerNet geosite-cn.srs 源');
		o.validate = api.validateHttpUrlOpt;

		o = s.taboption('geodata', form.Value, 'chnroute_url', _('区域 IPv4 路由表下载地址'),
			_('双核共用：用于生成内核 nftables 区域直连集合，命中流量保持硬件快转直通；留空使用默认聚合源。'));
		o.optional = true;
		api.CHN4_PRESETS.forEach(function(pair) {
			o.value(pair[0], pair[1]);
		});
		o.placeholder = _('留空使用默认源，或填写自定义 IPv4 CIDR 列表地址');
		o.validate = api.validateHttpUrlOpt;

		o = s.taboption('geodata', form.Value, 'chnroute6_url', _('区域 IPv6 前缀表下载地址'),
			_('双核共用：用于生成 IPv6 区域直连集合；支持自定义聚合 CIDR 文本源。'));
		o.optional = true;
		api.CHN6_PRESETS.forEach(function(pair) {
			o.value(pair[0], pair[1]);
		});
		o.placeholder = _('留空使用默认源，或填写自定义 IPv6 CIDR 列表地址');
		o.validate = api.validateHttpUrlOpt;

		o = s.taboption('geodata', form.Flag, 'geo_auto_update', _('每日自动更新精简地理库 / 规则集'),
			_('开启后按“配置文件”页设定的凌晨整点自动更新当前激活引擎所需的地理库或 .mrs / .srs 规则集。'));
		o.default = '0';

		/* Tab 2: Traffic & Destination Port Policy */
		o = s.taboption('route', form.Flag, 'override_enable', _('启用配置参数覆写'),
			_('开启后由本插件统一合成端口、虚拟接口、嗅探及 DNS 参数；关闭则完全按原始 YAML / JSON 运行。'));
		o.default = '1';

		o = s.taboption('route', form.Flag, 'bypass_cn', _('启用区域 IP 内核直连优化'),
			_('在进入核心前由 nftables 集合直接放行区域 IPv4/IPv6 地址，完整保留硬件流表与 NPU 线速转发。'));
		o.default = '1';

		o = s.taboption('route', form.ListValue, 'dport_mode', _('受管目标端口范围'),
			_('在“常用端口”或“自定义端口”模式下，非列表端口（如大流量 P2P 高位端口）将直接在内核层放行，不占用核心连接表。'));
		o.value('all', _('全端口接管（默认，适合全场景应用）'));
		o.value('common', _('仅常用 Web 与通讯端口（80 / 443 / 8080 / 8443）'));
		o.value('custom', _('自定义受管目标端口列表'));
		o.default = 'all';

		o = s.taboption('route', form.DynamicList, 'proxy_dports', _('自定义受管目标端口'),
			_('填写需要进入路由核心的目标端口、端口区间或协议限定端口（例如 80、443、8000-8080、tcp:8443、udp:3478）。'));
		o.validate = api.validatePortOrProtoRangeOpt;
		o.placeholder = '443';
		o.depends('dport_mode', 'custom');

		o = s.taboption('route', form.DynamicList, 'bypass_ports', _('直连豁免目标端口'),
			_('命中这些目标端口的 TCP/UDP 流量始终直连放行（支持 123、udp:123、tcp:8000-8080 等格式；前 16 个单端口将同步下发至 NPU 硬件旁路表）。'));
		o.validate = api.validatePortOrProtoRangeOpt;
		o.placeholder = 'udp:123';

		o = s.taboption('route', form.Flag, 'bypass_quic', _('抑制 UDP 443 (QUIC) 协议'),
			_('在转发链拦截发往外部的 UDP 443 报文，促使客户端自动回退为标准 TCP TLS 连接以提升吞吐稳定性。'));
		o.default = '0';

		o = s.taboption('route', form.Flag, 'sniffer_enable', _('启用协议域名嗅探'),
			_('自动提取 TLS SNI 与 HTTP Host 域名信息，修正纯 IP 连接的域名规则匹配精度。'));
		o.default = '1';
		o.depends('override_enable', '1');

		o = s.taboption('route', form.DynamicList, 'custom_rules', _('自定义高优先级路由规则'),
			_('按标准 TYPE,VALUE,POLICY 格式注入至规则集顶部（sing-box 模式下由 ucode 自动转译为原生 route rule）。'));
		o.placeholder = 'DOMAIN-SUFFIX,internal.lan,DIRECT';
		o.depends('override_enable', '1');

		/* Tab 3: DNS */
		o = s.taboption('dns', form.Flag, 'dns_hijack', _('接管局域网 DNS 请求'),
			_('将局域网终端发往 53 端口的解析请求重定向至核心内置 DNS 监听器。'));
		o.default = '1';

		o = s.taboption('dns', form.Flag, 'local_dns_hijack', _('接管路由器本机 DNS 请求'),
			_('在 output 链将路由器本机发往 127.0.0.1 / ::1 53 端口的 UDP/TCP 解析请求重定向至核心内置 DNS 监听器，避免本机服务（订阅更新、DDNS、终端查询等）绕过核心遭受 DNS 污染。已按 routing_mark 豁免核心自身上游查询；若关闭配置覆写且自定义配置未设 routing_mark/default_mark，请勿将 127.0.0.1:53 设为上游 DNS；需保留真实 IP 的本机域名（如 DDNS / WireGuard / 直连订阅）可加入下方 Fake-IP Filter。'));
		o.default = '0';
		o.depends('dns_hijack', '1');

		o = s.taboption('dns', form.Value, 'dns_port', _('内置 DNS 监听端口'));
		o.datatype = 'port';
		o.default = '1053';
		o.depends('override_enable', '1');

		o = s.taboption('dns', form.ListValue, 'dns_ipv6', _('IPv6 DNS 解析 (Mihomo)'),
			_('控制生成的 Mihomo DNS 配置是否返回 AAAA 记录，不改变 IPv6 流量支持。关闭后，仅有 AAAA 记录的域名可能无法解析；IPv6 Fake-IP 地址池仅在同时开启 IPv6 流量支持与 IPv6 DNS 解析时生成（若关闭 IPv6 流量支持但强制启用 IPv6 DNS 解析，仅 Fake-IP Filter 命中域名返回真实 AAAA 记录）。'));
		o.value('inherit', _('跟随 IPv6 流量设置（默认）'));
		o.value('1', _('启用'));
		o.value('0', _('禁用'));
		o.default = 'inherit';
		o.depends('override_enable', '1');

		o = s.taboption('dns', form.DynamicList, 'cn_dns', _('本地递归 DNS 服务器'),
			_('用于解析本地及直连域名的低延迟上游 DNS。'));
		o.placeholder = '223.5.5.5';
		o.depends('override_enable', '1');

		o = s.taboption('dns', form.DynamicList, 'node_dns', _('代理节点解析 DNS 服务器'),
			_('可选：专用于解析代理节点服务器域名（Mihomo proxy-server-nameserver / sing-box 代理出站 domain_resolver），支持域名型 DoH / DoT；留空时回退本地递归 DNS。'));
		o.placeholder = 'https://dns.example.com/dns-query';
		o.depends('override_enable', '1');

		o = s.taboption('dns', form.DynamicList, 'proxy_dns', _('上游安全 DNS 服务器'),
			_('用于解析远程规则域名的加密 DNS（支持 DoH / DoT / H3 协议地址）。'));
		o.placeholder = 'tls://8.8.8.8';
		o.depends('override_enable', '1');

		o = s.taboption('dns', form.Value, 'fakeip_v4', _('虚拟映射地址池 (IPv4)'));
		o.datatype = 'cidr4';
		o.default = '198.18.0.0/15';
		o.depends('override_enable', '1');

		o = s.taboption('dns', form.Value, 'fakeip_v6', _('虚拟映射地址池 (IPv6)'));
		o.datatype = 'cidr6';
		o.default = 'fc00::/18';
		o.depends('override_enable', '1');

		o = s.taboption('dns', form.DynamicList, 'fakeip_filter', _('真实 IP 解析豁免域名 (Fake-IP Filter)'),
			_('匹配的域名（如时间同步、内网探测、实时联机服务）直接返回真实 IP，不分配虚拟映射地址。'));
		o.placeholder = '+.lan';
		o.depends('override_enable', '1');

		return m.render().then(function(formEl) {
			return E('div', {}, [ geoTableWrap, formEl ]);
		});
	}
});
