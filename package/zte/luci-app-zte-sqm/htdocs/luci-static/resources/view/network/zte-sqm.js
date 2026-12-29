'use strict';
'require view';
'require dom';
'require poll';
'require fs';
'require ui';
'require uci';
'require rpc';
'require form';
'require network';
'require tools.widgets as widgets';
'require zte-sqm.common as sqmCommon';
'require zte-sqm.wizard as sqmWizard';
'require zte-sqm.audit as sqmAudit';
'require zte-sqm.drill as sqmDrill';
'require zte-sqm.device as sqmDevice';
'require zte-sqm.modern as sqmModern';

var QUEUE_META = sqmCommon.QUEUE_META;
var WEIGHT_PRESETS = sqmCommon.WEIGHT_PRESETS;
var matchWeightPreset = sqmCommon.matchWeightPreset;
var fmtBytes = sqmCommon.fmtBytes;
var fmtKbps = sqmCommon.fmtKbps;
var fmtLiveRateKbps = sqmCommon.fmtLiveRateKbps;
var fmtCompactNum = sqmCommon.fmtCompactNum;
var localTodayYmd = sqmCommon.localTodayYmd;
var describeOafDb = sqmCommon.describeOafDb;
var fmtClock = sqmCommon.fmtClock;
var iconSvg = sqmCommon.iconSvg;

var CUSTOM_OAF_PATH = '/etc/sqm-npu/custom_oaf.cfg';
var OAF_DB_PATH = '/etc/sqm-npu/oaf.db';
var OAF_DB_STAGE_PATH = '/tmp/sqm-npu-oaf.db.upload';

/* Optional app-icon pack carried inside the user's oaf.db (ZOAF v3):
 * zte-core extracts it to /tmp/run/sqm-npu-icons, and the static path
 * /luci-static/resources/zte-sqm-icons is a symlink to that tmpfs dir.
 * The repo/firmware carry zero icon assets; without an icon pack every
 * chip renders as plain text. Sprite/apps.json URLs are cache-busted
 * with the oaf.db CRC/size so replacing oaf.db refreshes immediately. */
var APP_ICON_MAP = {};
var APP_ICON_SPRITE = '';
var APP_ICON_COLS = 24;
var APP_ICON_VER = '';
var APP_ICON_LOADING = false;
var APP_ICON_LOADING_VER = '';
var APP_ICON_REQ_SEQ = 0;
var APP_ICON_FAIL_VER = '';
var APP_ICON_RETRY_AT = 0;

function resetIconPack() {
	APP_ICON_REQ_SEQ++;
	APP_ICON_MAP = {};
	APP_ICON_SPRITE = '';
	APP_ICON_COLS = 24;
	APP_ICON_VER = '';
	APP_ICON_LOADING = false;
	APP_ICON_LOADING_VER = '';
	APP_ICON_FAIL_VER = '';
	APP_ICON_RETRY_AT = 0;
}

function loadIconPack(cfg, onReady) {
	if (!cfg || !cfg.oaf_db_present || cfg.oaf_db_valid === false ||
	    cfg.oaf_db_enabled === false || cfg.oaf_db_icons !== true) {
		resetIconPack();
		return;
	}
	var ver = String(Number(cfg.oaf_db_crc) || 0) + '_' +
		String(Number(cfg.oaf_db_size) || 0) + '_' +
		String(Number(cfg.oaf_db_icon_bytes) || 0);
	if (ver === APP_ICON_VER && APP_ICON_SPRITE)
		return;
	if (APP_ICON_VER && ver !== APP_ICON_VER) {
		APP_ICON_MAP = {};
		APP_ICON_SPRITE = '';
		APP_ICON_VER = '';
	}
	if (APP_ICON_LOADING && APP_ICON_LOADING_VER === ver)
		return;
	if (APP_ICON_FAIL_VER === ver && Date.now() < APP_ICON_RETRY_AT)
		return;
	if (typeof fetch !== 'function' || typeof L === 'undefined' || !L ||
	    typeof L.resource !== 'function')
		return;
	var reqSeq = ++APP_ICON_REQ_SEQ;
	APP_ICON_LOADING = true;
	APP_ICON_LOADING_VER = ver;
	var verParam = encodeURIComponent(ver);
	fetch(L.resource('zte-sqm-icons/apps.json') + '?v=' + verParam)
		.then(function(r) { return r && r.ok ? r.json() : null; })
		.then(function(j) {
			if (reqSeq !== APP_ICON_REQ_SEQ)
				return;
			var spriteUrl = L.resource('zte-sqm-icons/sprite.webp') + '?v=' + verParam;
			if (j && j.apps && typeof j.apps === 'object' && !Array.isArray(j.apps) &&
			    !/['"()\\\r\n]/.test(spriteUrl)) {
				var cols = Math.floor(Number(j.cols));
				APP_ICON_MAP = j.apps;
				APP_ICON_COLS = (isFinite(cols) && cols >= 1 && cols <= 256) ? cols : 24;
				APP_ICON_SPRITE = spriteUrl;
				APP_ICON_VER = ver;
				APP_ICON_FAIL_VER = '';
				APP_ICON_RETRY_AT = 0;
				if (typeof onReady === 'function')
					onReady();
			} else {
				APP_ICON_MAP = {};
				APP_ICON_SPRITE = '';
				APP_ICON_VER = '';
				APP_ICON_FAIL_VER = ver;
				APP_ICON_RETRY_AT = Date.now() + 15000;
			}
		})
		.catch(function() {
			if (reqSeq !== APP_ICON_REQ_SEQ)
				return;
			APP_ICON_MAP = {};
			APP_ICON_SPRITE = '';
			APP_ICON_VER = '';
			APP_ICON_FAIL_VER = ver;
			APP_ICON_RETRY_AT = Date.now() + 15000;
		})
		.then(function() {
			if (reqSeq === APP_ICON_REQ_SEQ) {
				APP_ICON_LOADING = false;
				APP_ICON_LOADING_VER = '';
			}
		});
}

function appIconEl(appId) {
	if (!appId || !APP_ICON_SPRITE)
		return null;
	var key = String(appId);
	if (!Object.prototype.hasOwnProperty.call(APP_ICON_MAP, key))
		return null;
	var pos = APP_ICON_MAP[key];
	if (!Array.isArray(pos) || pos.length < 2)
		return null;
	var col = Number(pos[0]);
	var row = Number(pos[1]);
	if (!isFinite(col) || !isFinite(row) || col < 0 || row < 0)
		return null;
	return E('span', {
		'class': 'zsqm-appico',
		'style': 'background-image:url(\'' + APP_ICON_SPRITE + '\');' +
			'background-size:' + (APP_ICON_COLS * 16) + 'px auto;' +
			'background-position:-' + (col * 16) + 'px -' + (row * 16) + 'px;'
	});
}

var callUciCommit = rpc.declare({
	object: 'uci',
	method: 'commit',
	params: [ 'config' ],
	reject: true
});


var PIE_PALETTE = [
	'#2563eb', '#f97316', '#10b981', '#8b5cf6', '#06b6d4',
	'#ec4899', '#eab308', '#14b8a6', '#6366f1', '#ef4444',
	'#84cc16', '#64748b'
];


var WEEKDAY_ITEMS = [
	{ bit: 1, val: '1', label: _('Mon') },
	{ bit: 2, val: '2', label: _('Tue') },
	{ bit: 3, val: '3', label: _('Wed') },
	{ bit: 4, val: '4', label: _('Thu') },
	{ bit: 5, val: '5', label: _('Fri') },
	{ bit: 6, val: '6', label: _('Sat') },
	{ bit: 0, val: '0', label: _('Sun') }
];


function resolveSafeTodayYmd(hist) {
	var raw = String((hist && hist.today) || '').trim();
	if (/^\d{4}-\d{2}-\d{2}$/.test(raw) && raw >= '2024-01-01' && raw <= '2099-12-31')
		return raw;
	return localTodayYmd();
}

function shiftYmd(ymdStr, deltaDays) {
	var m = /^(\d{4})-(\d{2})-(\d{2})$/.exec(String(ymdStr || ''));
	if (!m) return ymdStr || '';
	var dt = new Date(Date.UTC(parseInt(m[1], 10), parseInt(m[2], 10) - 1, parseInt(m[3], 10) + (Number(deltaDays) || 0)));
	var pad = function(x) { return (x < 10 ? '0' : '') + x; };
	return dt.getUTCFullYear() + '-' + pad(dt.getUTCMonth() + 1) + '-' + pad(dt.getUTCDate());
}

function fmtHistTs(tsSec) {
	var t = Number(tsSec) || 0;
	if (t <= 0) return _('Not yet flushed');
	var d = new Date(t * 1000);
	var pad = function(x) { return (x < 10 ? '0' : '') + x; };
	return pad(d.getMonth() + 1) + '-' + pad(d.getDate()) + ' ' + pad(d.getHours()) + ':' + pad(d.getMinutes());
}

function fmtFlushInterval(min) {
	var m = Number(min);
	if (!m || m <= 0) return _('Only at day rollover / shutdown');
	if (m % 60 === 0) return _('every') + ' ' + (m / 60) + 'h';
	return _('every') + ' ' + m + 'm';
}

function cleanAppLabel(raw) {
	var s = String(raw == null ? '' : raw).trim();
	s = s.replace(/^(?:自定义|扩展)\s*[·\-_/]\s*/, '');
	s = s.replace(/[_-]app\d+$/i, '').trim();
	s = s.replace(/\s*·\s*([^·]+?)[_-]app\d+$/i, ' · $1');
	return s || _('Network apps');
}

function clampFlowPct(v) {
	var n = Number(v);
	if (!isFinite(n)) return 0;
	if (n < 0) return 0;
	if (n > 100) return 100;
	return n;
}

function fmtDuration(sec) {
	var s = Math.max(0, Math.floor(Number(sec) || 0));
	if (s <= 0) return _('< 1s');
	if (s < 60) return s + _('s');
	var m = Math.floor(s / 60), rs = s % 60;
	if (m < 60) return m + _('min') + (rs > 0 ? (rs + _('s')) : '');
	var h = Math.floor(m / 60), rm = m % 60;
	return h + _('h') + (rm > 0 ? (rm + _('min')) : '');
}

/* =====================================================================
 * 实时 OAF 应用命中排行：按应用合并 + 点击展开每终端用量明细
 *
 * 数据源（sqm-npu-ctl mac-snap）：
 *   clients[].apps[] = { app_id, cat_id, cat_name, app_name, label,
 *                        custom, queue, hits, active_sec, bytes }
 * 降级数据源（sqm-npu-ctl status）：
 *   app_hits[] = { kind, app_id, cat_id, custom, name, queue, hits }
 *   —— 仅全局命中、无终端维度，按应用合并后展示但无法给出每终端明细。
 *
 * 以下聚合/排序函数均为纯数据函数（不触碰 DOM），便于
 * _review/sqm-merge 离线 fixture 直接加载本文件调用验证。
 * ===================================================================== */

/* 合并键：有 app_id 时按 app_id 合并（同一应用跨终端/跨队列只保留一条）；
 * app_id=0 的未归类/扩展流量按 cat_id + label 合并，避免误合不同应用。 */

var L10N_KNOWN_ZH = {
	'游戏对战': 'Gaming', '实时通话': 'Real-time calls', '直播互动': 'Live streaming', '影音流媒': 'Video & audio', '社交通讯': 'Social & messaging',
	'网页资讯': 'Web & news', '办公协作': 'Office & collaboration', '云盘同步': 'Cloud sync', '高速下载': 'Fast downloads', '代理隧道': 'Proxy tunnels',
	'P2P雷区': 'P2P traffic', '系统控制': 'System control', '其他流量': 'Other traffic', '未归类流量': 1, '网络应用': 'Network apps',
	'扩展应用': 1, '未识别': 1, '未细分': 1
};
/* Names of the applications shipped in the built-in OAF catalogue. The rule
 * database itself belongs to the user, so anything outside this table keeps
 * the name the user gave it. */
var L10N_APP_ZH = {
	'115网盘': '115 Pan', '123网盘': '123 Pan', '1688': '1688.com', '360安全卫士': '360 Security Guard',
	'360软件管家': '360 Software Manager', 'Apple音乐': 'Apple Music', 'KK直播': 'KK Live', 'OPPO应用商店': 'OPPO App Store',
	'QQ短视频': 'QQ Short Video', 'QQ音乐': 'QQ Music', 'QQ飞车': 'QQ Speed', 'UC视频': 'UC Video',
	'UU加速器': 'UU Accelerator', 'WPS/金山软件': 'WPS / Kingsoft', 'vivo商店': 'vivo Store', 'windows更新': 'Windows Update',
	'一直播': 'Yizhibo', '中国电信': 'China Telecom', '中国移动': 'China Mobile', '中国联通': 'China Unicom',
	'中国银行': 'Bank of China', '亚马逊': 'Amazon', '交通银行': 'Bank of Communications', '京东': 'JD.com',
	'人人视频': 'Renren Video', '什么值得买': 'SMZDM', '今日头条视频': 'Toutiao Video', '伊对': 'Yidui',
	'优酷&酷喵': 'Youku & Kumiao', '使命召唤': 'Call of Duty', '保卫萝卜4': 'Tap Battle', '光遇': 'Sky: Children of the Light',
	'农业银行': 'Agricultural Bank of China', '千千音乐': 'Qianqian Music', '华为云': 'Huawei Cloud', '华为应用市场': 'Huawei AppGallery',
	'华军软件园': 'Huajun Software Park', '原神': 'Genshin Impact', '向日葵': 'Sunlogin', '和平精英': 'Peacekeeper Elite',
	'咪咕视频': 'Migu Video', '哔哩哔哩': 'Bilibili', '唯品会': 'Vipshop', '唱吧': 'Changba',
	'喜马拉雅': 'Ximalaya', '国美': 'Gome', '坚果云': 'Nutstore', '城通云盘': 'Chengtong Cloud',
	'多闪': 'Duoshan', '大众点评': 'Dianping', '天翼云盘': 'Tianyi Cloud', '天龙八部': 'Dragon Raja',
	'央视频': 'Yang Video', '好看视频': 'Haokan Video', '宜家家居': 'IKEA', '小米应用商店': 'Xiaomi App Store',
	'小米有品': 'Youpin', '小红书': 'Xiaohongshu', '崩坏3': 'Honkai Impact 3rd', '工商银行': 'ICBC',
	'应用宝': 'Tencent MyApp', '建设银行': 'China Construction Bank', '开心消消乐': 'Happy Match', '当当网': 'Dangdang',
	'得物': 'Dewu', '微信': 'WeChat', '微信支付': 'WeChat Pay', '微博': 'Weibo',
	'微店': 'Weidian', '微视': 'Weishi', '必应': 'Bing', '快手': 'Kuaishou',
	'懒人听书': 'Lazy Audio', '我的世界': 'Minecraft', '抖音': 'Douyin', '抖音商城': 'Douyin Store',
	'招商银行': 'China Merchants Bank', '拼多多': 'Pinduoduo', '拼多多视频': 'Pinduoduo Video', '探探': 'Tantan',
	'搜狐视频': 'Sohu Video', '支付宝': 'Alipay', '斗破苍穹': 'Battle Through the Heavens', '斗鱼': 'Douyu',
	'新浪': 'Sina', '新浪视频': 'Sina Video', '明日之后': 'State of Survival', '有道词典': 'Youdao Dictionary',
	'梦幻西游': 'Fantasy Westward Journey', '派派': 'Piai', '淘宝': 'Taobao', '火山小视频': 'Huoshan Video',
	'炉石传说': 'Hearthstone', '爱奇艺': 'iQIYI', '率土之滨': 'Three Kingdoms Strategy', '王者荣耀': 'Honor of Kings',
	'球球大作战': 'Battle of Balls', '电脑管家': 'PC Manager', '百度': 'Baidu', '百度助手': 'Bidu Assistant',
	'百度地图': 'Baidu Maps', '百度文库': 'Baidu Wenku', '百度百科': 'Baidu Baike', '百度直播': 'Baidu Live',
	'百度知道': 'Baidu Zhidao', '百度视频': 'Baidu Video', '百度贴吧': 'Baidu Tieba', '皇室战争': 'Clash Royale',
	'知乎': 'Zhihu', '移动云盘': 'Mobile Cloud', '第五人格': 'Identity V', '红警OL': 'Red Alert Online',
	'网易': 'NetEase', '网易CC': 'NetEase CC', '网易严选': 'Yanxuan', '网易云音乐': 'NetEase Cloud Music',
	'网易大神': 'NetEase Dash', '网易新闻视频': 'NetEase News Video', '联通云盘': 'Unicom Cloud', '腾讯云游戏': 'Tencent Cloud Gaming',
	'腾讯会议': 'Tencent Meeting', '腾讯加速器': 'Tencent Accelerator', '腾讯微云': 'Tencent Weiyun', '腾讯文档': 'Tencent Docs',
	'腾讯视频': 'Tencent Video', '芒果tv': 'Mango TV', '苏宁易购': 'Suning', '英雄联盟': 'League of Legends',
	'英雄联盟手游': 'League of Legends Mobile', '荒野行动': 'Knives Out', '蓝奏云': 'Lanzou Cloud', '蘑菇街': 'Mogu Street',
	'虎牙直播': 'Huya Live', '虾米音乐': 'Xiami Music', '西瓜视频': 'Xigua Video', '视频号': 'WeChat Channels',
	'豆瓣FM': 'Douban FM', '赛尔号': 'Seer', '跑跑卡丁车': 'Crazyracing Kartrider', '转转': 'Zhuanzhuan',
	'迅雷': 'Xunlei', '迷你世界': 'Mini World', '酷安': 'CoolApk', '酷我音乐': 'Kuwo Music',
	'酷狗音乐': 'Kugou Music', '金铲铲之战': 'Battle of Golden Spatula', '钉钉': 'DingTalk', '闲鱼': 'Xianyu',
	'闲鱼视频': 'Xianyu Video', '阴阳师': 'Onmyoji', '阿里云盘': 'Aliyun Drive', '陌陌': 'Momo',
	'韩剧TV': 'Korean Drama TV', '飞书': 'Feishu', '香肠派对': 'Sausage Party', '高德地图': 'Amap',
	'魅族应用商店': 'Meizu App Store', '鲁大师': 'Master Lu',
};
/* Translate fixed Chinese category / catalogue-app names from backend data;
 * custom app names and hostnames stay as typed by the user. */
function l10nName(name) {
	var v = String(name == null ? '' : name).trim();
	if (!v)
		return '';
	var key = L10N_KNOWN_ZH[v] || L10N_APP_ZH[v];
	return key ? _(key) : v;
}
function l10nLabel(label) {
	return String(label == null ? '' : label).split('·').map(function(part) {
		return l10nName(part);
	}).filter(Boolean).join(' · ');
}
function l10nCatApp(cat, app) {
	var c = l10nName(cat), a = l10nLabel(app);
	return (c && a && c !== a) ? (c + ' · ' + a) : (a || c);
}
function l10nWarning(w) {
	var v = String(w == null ? '' : w);
	var m = /^硬件流控桶已使用 (\d+)\/(\d+)（≥80%），请清理临时限速或规划扩容$/.exec(v);
	if (m)
		return _('Hardware shaping buckets at %s/%s (≥80%); clear temporary limits or plan for expansion').format(m[1], m[2]);
	var known = {
		'NPU QoS 控制不可用，SQM 配置不会生效': 'NPU QoS control unavailable; SQM configuration will not take effect',
		'外部规则库 oaf.db 未安装，应用识别回退为端口/协议分类': 'External rule database oaf.db is not installed; app identification falls back to port/protocol classification'
	};
	return known[v] ? _(known[v]) : v;
}

function appRankKey(ap) {
	var aid = Number(ap && ap.app_id) || 0;
	if (aid > 0)
		return 'app:' + aid;
	return 'cat:' + (Number(ap && ap.cat_id) || 0) + '|' +
		String((ap && (ap.label || ap.app_name)) || '');
}

function appRankCatName(catId, catName) {
	var nm = String(catName == null ? '' : catName).trim();
	if (nm)
		return l10nName(nm);
	var cid = Number(catId) || 0;
	for (var i = 0; i < ALL_CAT_DEFS.length; i++) {
		if (ALL_CAT_DEFS[i].id === cid)
			return l10nName(ALL_CAT_DEFS[i].name);
	}
	return cid > 0 ? (_('Category #') + cid) : _('Other traffic');
}

function appRankQueueList(queues) {
	var qs = [];
	(Array.isArray(queues) ? queues : []).forEach(function(q) {
		var n = Number(q);
		if (isFinite(n) && n >= 0 && qs.indexOf(n) < 0)
			qs.push(n);
	});
	qs.sort(function(a, b) { return a - b; });
	return qs;
}

/* 单队列显示 Q4，多队列显示 Q2/Q4，超过 4 个显示“多队列” */
function appRankQueueText(queues) {
	var qs = appRankQueueList(queues);
	if (!qs.length)
		return '—';
	if (qs.length <= 4)
		return qs.map(function(q) { return 'Q' + q; }).join('/');
	return _('Multi-queue');
}

/* 后端字符串一律走显式文本节点。
 * LuCI 24.10/主干 dom.append() 实测：数组子项里的字符串会经
 * document.createTextNode() 渲染，但“单个字符串标量子项”会走 node.innerHTML；
 * 因此 hostname/ip/mac/应用名等不可信字符串绝不以标量字符串形式传给 E()。 */
function txt(v) {
	return document.createTextNode(v === null || v === undefined ? '' : String(v));
}

function appRankTextNode(v) {
	var s = (v === null || v === undefined) ? '' : String(v);
	if (typeof document !== 'undefined' && document &&
	    typeof document.createTextNode === 'function')
		return document.createTextNode(s);
	return s;
}

/* 应用标题：优先使用后端完整 label（形如“影音流媒 · 抖音”） */
function appRankTitle(item) {
	var label = String((item && item.label) || '').trim();
	if (label && label.indexOf('·') >= 0)
		return label;
	var cat = String((item && item.catName) || '').trim();
	var app = String((item && (item.appName || item.label)) || '').trim();
	if (cat && app && cat !== app)
		return cat + ' · ' + app;
	return app || cat || _('Network apps');
}

/* 按 app_id（app_id=0 时按 cat_id+label）合并 mac-snap 各终端 apps[] */
function aggregateAppRank(clients) {
	var src = Array.isArray(clients) ? clients : [];
	var byKey = {};
	var out = [];

	src.forEach(function(cl) {
		if (!cl || typeof cl !== 'object')
			return;
		var apps = Array.isArray(cl.apps) ? cl.apps : [];
		var mac = String(cl.mac || '').toLowerCase();
		var hostname = String(cl.hostname == null ? '' : cl.hostname);
		var ip = String(cl.ip || '');
		apps.forEach(function(ap) {
			if (!ap || typeof ap !== 'object')
				return;
			var hits = Number(ap.hits) || 0;
			var bytes = Number(ap.bytes) || 0;
			var asec = Number(ap.active_sec) || 0;
			if (hits <= 0 && bytes <= 0)
				return;
			var key = appRankKey(ap);
			var item = byKey[key];
			if (!item) {
				item = byKey[key] = {
					key: key,
					appId: Number(ap.app_id) || 0,
					catId: Number(ap.cat_id) || 0,
					catName: appRankCatName(ap.cat_id, ap.cat_name),
					label: l10nLabel(cleanAppLabel(ap.label || ap.app_name || '')),
					appName: l10nLabel(cleanAppLabel(ap.app_name || ap.label || '')),
					custom: !!ap.custom,
					totalHits: 0,
					totalBytes: 0,
					totalActiveSec: 0,
					queues: [],
					clients: []
				};
				out.push(item);
			}
			item.totalHits += hits;
			item.totalBytes += bytes;
			item.totalActiveSec += asec;
			if (ap.custom)
				item.custom = true;
			var q = Number(ap.queue);
			if (isFinite(q) && q >= 0 && item.queues.indexOf(q) < 0)
				item.queues.push(q);

			/* 同一终端可能因多条命中/多队列出现多次，按 mac 合并为一行 */
			var cr = null;
			for (var ci = 0; ci < item.clients.length; ci++) {
				if (item.clients[ci].mac === mac) {
					cr = item.clients[ci];
					break;
				}
			}
			if (!cr) {
				cr = {
					mac: mac,
					ip: ip,
					hostname: hostname,
					queues: [],
					hits: 0,
					bytes: 0,
					activeSec: 0
				};
				item.clients.push(cr);
			}
			if (!cr.hostname && hostname)
				cr.hostname = hostname;
			if (!cr.ip && ip)
				cr.ip = ip;
			cr.hits += hits;
			cr.bytes += bytes;
			cr.activeSec += asec;
			if (isFinite(q) && q >= 0 && cr.queues.indexOf(q) < 0)
				cr.queues.push(q);
		});
	});

	out.forEach(function(item) {
		item.queues = appRankQueueList(item.queues);
		item.clients.forEach(function(cr) { cr.queues = appRankQueueList(cr.queues); });
		item.clientCount = item.clients.length;
		item.clients.sort(function(a, b) {
			return (b.bytes - a.bytes) || (b.hits - a.hits) || (b.activeSec - a.activeSec);
		});
	});

	/* 主排序：命中流数降序，其次流量降序，最后按名称保证稳定 */
	out.sort(function(a, b) {
		return (b.totalHits - a.totalHits) || (b.totalBytes - a.totalBytes) ||
			(a.label < b.label ? -1 : (a.label > b.label ? 1 : 0));
	});
	return out;
}

/* 降级：仅 status.app_hits（无终端维度）时按同一合并键去掉重复应用条目 */
function aggregateLegacyAppHits(appHits) {
	var src = Array.isArray(appHits) ? appHits : [];
	var byKey = {};
	var out = [];

	src.forEach(function(ah) {
		if (!ah || typeof ah !== 'object')
			return;
		var hits = Number(ah.hits) || 0;
		if (hits <= 0)
			return;
		var aid = Number(ah.app_id) || 0;
		var cid = Number(ah.cat_id) || 0;
		var label = cleanAppLabel(ah.name || _('Other traffic · Unclassified'));
		var key = aid > 0 ? ('app:' + aid) : ('cat:' + cid + '|' + label);
		var item = byKey[key];
		if (!item) {
			var shortName = label.indexOf('·') >= 0
				? label.split('·').pop().trim()
				: label;
			item = byKey[key] = {
				key: key,
				appId: aid,
				catId: cid,
				catName: appRankCatName(cid, ''),
				label: label,
				appName: shortName || label,
				custom: !!ah.custom,
				totalHits: 0,
				totalBytes: 0,
				totalActiveSec: 0,
				queues: [],
				clients: [],
				clientCount: 0,
				legacy: true
			};
			out.push(item);
		}
		item.totalHits += hits;
		var q = Number(ah.queue);
		if (isFinite(q) && q >= 0 && item.queues.indexOf(q) < 0)
			item.queues.push(q);
	});

	out.forEach(function(item) { item.queues = appRankQueueList(item.queues); });
	out.sort(function(a, b) {
		return (b.totalHits - a.totalHits) ||
			(a.label < b.label ? -1 : (a.label > b.label ? 1 : 0));
	});
	return out;
}

function appRankClientCount(clients) {
	var seen = {};
	var n = 0;
	(Array.isArray(clients) ? clients : []).forEach(function(cl) {
		var m = String((cl && cl.mac) || '').toLowerCase();
		if (m && !seen[m]) {
			seen[m] = 1;
			n++;
		}
	});
	return n;
}

/* 弹窗明细行：按 bytes 降序，其次 hits */
function appRankDetailRows(item) {
	var rows = (item && Array.isArray(item.clients)) ? item.clients.slice() : [];
	rows.sort(function(a, b) {
		return (b.bytes - a.bytes) || (b.hits - a.hits) || (b.activeSec - a.activeSec);
	});
	return rows;
}

/* 统一入口：merge = mac-snap 每终端数据可用；legacy = 仅 status.app_hits；empty = 无数据 */
function buildAppRankPlan(appHits, clients) {
	var merged = aggregateAppRank(clients);
	if (merged.length)
		return { mode: 'merge', items: merged, clientCount: appRankClientCount(clients) };
	var legacy = aggregateLegacyAppHits(appHits);
	if (legacy.length)
		return { mode: 'legacy', items: legacy, clientCount: 0 };
	return { mode: 'empty', items: [], clientCount: 0 };
}

var ALL_CAT_DEFS = [
	{ id: 1, name: _('Gaming'), color: '#ef4444' },
	{ id: 2, name: _('Real-time calls'), color: '#f97316' },
	{ id: 3, name: _('Live streaming'), color: '#eab308' },
	{ id: 4, name: _('Video & audio'), color: '#10b981' },
	{ id: 5, name: _('Social & messaging'), color: '#06b6d4' },
	{ id: 6, name: _('Web & news'), color: '#2563eb' },
	{ id: 7, name: _('Office & collaboration'), color: '#8b5cf6' },
	{ id: 8, name: _('Cloud sync'), color: '#ec4899' },
	{ id: 9, name: _('Fast downloads'), color: '#6366f1' },
	{ id: 10, name: _('Proxy tunnels'), color: '#14b8a6' },
	{ id: 11, name: _('P2P traffic'), color: '#94a3b8' },
	{ id: 12, name: _('System control'), color: '#64748b' }
];

function slotToTimeRange(slot) {
	var s = Math.max(0, Math.min(47, Number(slot) || 0));
	var sh = Math.floor(s / 2), sm = (s % 2) * 30;
	var eh = Math.floor((s + 1) / 2), em = ((s + 1) % 2) * 30;
	var pad = function(x) { return (x < 10 ? '0' : '') + x; };
	return pad(sh) + ':' + pad(sm) + '–' + (eh === 24 ? '24:00' : pad(eh) + ':' + pad(em));
}

function daysMaskText(mask) {
	var m = (Number(mask) || 0) & 0x7f;
	if (m === 0x7f) return _('Daily');
	if (m === 0x3e) return _('Weekdays (Mon–Fri)');
	if (m === 0x41) return _('Weekends (Sat–Sun)');
	var out = [];
	WEEKDAY_ITEMS.forEach(function(w) {
		if (m & (1 << w.bit)) out.push(w.label);
	});
	return out.length ? out.join(' ') : _('No days selected');
}

function weekdaysStrText(raw) {
	var s = String(raw || 'all').trim().toLowerCase();
	if (!s || s === 'all' || s === '*') return _('Daily');
	if (s === 'weekdays' || s === 'workdays' || s === '1,2,3,4,5') return _('Weekdays');
	if (s === 'weekend' || s === 'weekends' || s === '0,6' || s === '6,0' || s === '6,7') return _('Weekends');
	var mask = 0;
	s.split(/[\s,]+/).forEach(function(tok) {
		var d = parseInt(tok, 10);
		if (!isNaN(d)) {
			if (d === 7) d = 0;
			if (d >= 0 && d <= 6) mask |= (1 << d);
		}
	});
	return daysMaskText(mask);
}

function svgEl(tag, attrs, children) {
	var el = document.createElementNS('http://www.w3.org/2000/svg', tag);
	if (attrs) {
		Object.keys(attrs).forEach(function(k) {
			if (attrs[k] !== null && attrs[k] !== undefined)
				el.setAttribute(k, String(attrs[k]));
		});
	}
	if (Array.isArray(children)) {
		children.forEach(function(c) {
			if (c) el.appendChild(c);
		});
	} else if (typeof children === 'string') {
		el.textContent = children;
	}
	return el;
}

function dbIconSvg(size) {
	var s = size || 14;
	return svgEl('svg', {
		'width': s,
		'height': s,
		'viewBox': '0 0 16 16',
		'fill': 'none',
		'stroke': 'currentColor',
		'stroke-width': '1.4',
		'stroke-linecap': 'round',
		'stroke-linejoin': 'round',
		'aria-hidden': 'true',
		'style': 'flex-shrink:0;display:inline-block;vertical-align:middle;'
	}, [
		svgEl('ellipse', { 'cx': '8', 'cy': '3.5', 'rx': '5.5', 'ry': '2' }),
		svgEl('path', { 'd': 'M2.5 3.5v9c0 1.1 2.46 2 5.5 2s5.5-.9 5.5-2v-9' }),
		svgEl('path', { 'd': 'M2.5 8c0 1.1 2.46 2 5.5 2s5.5-.9 5.5-2' })
	]);
}

function isUploadCancelled(err) {
	if (!err) return true;
	var msg = String(err.message || err);
	return msg === 'null' || /cancel/i.test(msg);
}


/* ds_bt_mode values the backend reads as "software" (mode 2) */
function isDsBtSoftware(v) {
	if (v == null) return false;
	v = String(v);
	/* parse_ds_bt_mode_str(): strcasecmp(s, "software") || strcmp(s, "2") */
	return v.toLowerCase() === 'software' || v === '2';
}

function describeDsBtStatus(cfg, queueSplit) {
	if (!queueSplit) return '';
	var mode = Number(cfg.ds_bt_mode);
	var lvl = Number(cfg.hi_prio_level) || 0;
	if (mode === 0) return _('Downlink shaping: DWRR only');
	if (mode === 2) return _('Downlink shaping: BT soft queue (CPU, not hardware)');
	if (mode === 1) {
		return _('Downlink shaping: constant PLCR') + (cfg.ds_bt_rate_kbps ? (' (BT ' + fmtKbps(cfg.ds_bt_rate_kbps) + ')') : '');
	}
	var stageText = lvl >= 2 ? _('Heavy throttling Q7+Q6') : (lvl === 1 ? _('Light throttling Q7') : _('Full speed when idle'));
	return _('download suppression: three-stage smart ·') + ' ' + stageText;
}



var STYLESHEET = (function() {
	var lightTokens = [
		'color-scheme:light;',
		'--zsqm-surface:#ffffff;',
		'--zsqm-surface-alt:#f8fafc;',
		'--zsqm-surface-subtle:#f1f5f9;',
		'--zsqm-surface-hover:#eff6ff;',
		'--zsqm-surface-active:#eff6ff;',
		'--zsqm-input-bg:#ffffff;',
		'--zsqm-text:#0f172a;',
		'--zsqm-text-sec:#334155;',
		'--zsqm-text-muted:#475569;',
		'--zsqm-border:#cbd5e1;',
		'--zsqm-border-soft:#e2e8f0;',
		'--zsqm-bar-track:#e2e8f0;',
		'--zsqm-accent:#2563eb;',
		'--zsqm-accent-text:#1d4ed8;',
		'--zsqm-accent-border:#3b82f6;',
		'--zsqm-teal:#0f766e;',
		'--zsqm-teal-bg:#ccfbf1;',
		'--zsqm-teal-border:#5eead4;',
		'--zsqm-teal-fg:#0f766e;',
		'--zsqm-ok-bg:#dcfce7;',
		'--zsqm-ok-border:#86efac;',
		'--zsqm-ok-fg:#166534;',
		'--zsqm-warn-bg:#fef3c7;',
		'--zsqm-warn-border:#fcd34d;',
		'--zsqm-warn-fg:#92400e;',
		'--zsqm-err-bg:#fee2e2;',
		'--zsqm-err-border:#fca5a5;',
		'--zsqm-err-fg:#991b1b;',
		'--zsqm-info-bg:#dbeafe;',
		'--zsqm-info-border:#93c5fd;',
		'--zsqm-info-fg:#1e40af;',
		'--zsqm-purple-bg:#ede9fe;',
		'--zsqm-purple-border:#c4b5fd;',
		'--zsqm-purple-fg:#5b21b6;',
		'--zsqm-neutral-bg:#f1f5f9;',
		'--zsqm-neutral-border:#cbd5e1;',
		'--zsqm-neutral-fg:#334155;',
		'--zsqm-btn-pri-bg:#1d4ed8;',
		'--zsqm-btn-ok-bg:#0f766e;',
		'--zsqm-btn-err-bg:#b91c1c;',
		'--zsqm-btn-on-solid:#ffffff;',
		'--zsqm-qbar-ok:#10b981;',
		'--zsqm-qbar-err:#ef4444;'
	].join('');

	var darkTokens = [
		'color-scheme:dark;',
		'--zsqm-surface:#1e2430;',
		'--zsqm-surface-alt:#252d3b;',
		'--zsqm-surface-subtle:#2b3445;',
		'--zsqm-surface-hover:#283548;',
		'--zsqm-surface-active:#1d3254;',
		'--zsqm-input-bg:#151b26;',
		'--zsqm-text:#f1f5f9;',
		'--zsqm-text-sec:#cbd5e1;',
		'--zsqm-text-muted:#94a3b8;',
		'--zsqm-border:#3b475c;',
		'--zsqm-border-soft:#2e384b;',
		'--zsqm-bar-track:#334155;',
		'--zsqm-accent:#60a5fa;',
		'--zsqm-accent-text:#93c5fd;',
		'--zsqm-accent-border:#60a5fa;',
		'--zsqm-teal:#5eead4;',
		'--zsqm-teal-bg:#11383b;',
		'--zsqm-teal-border:#1f6f75;',
		'--zsqm-teal-fg:#5eead4;',
		'--zsqm-ok-bg:#133629;',
		'--zsqm-ok-border:#226349;',
		'--zsqm-ok-fg:#86efac;',
		'--zsqm-warn-bg:#3b2a12;',
		'--zsqm-warn-border:#78531a;',
		'--zsqm-warn-fg:#fcd34d;',
		'--zsqm-err-bg:#3f1a22;',
		'--zsqm-err-border:#7f2d3c;',
		'--zsqm-err-fg:#fca5a5;',
		'--zsqm-info-bg:#172e54;',
		'--zsqm-info-border:#2b528f;',
		'--zsqm-info-fg:#93c5fd;',
		'--zsqm-purple-bg:#2b1f4a;',
		'--zsqm-purple-border:#523b8a;',
		'--zsqm-purple-fg:#d8b4fe;',
		'--zsqm-neutral-bg:#2b3445;',
		'--zsqm-neutral-border:#475569;',
		'--zsqm-neutral-fg:#e2e8f0;',
		'--zsqm-btn-pri-bg:#1d4ed8;',
		'--zsqm-btn-ok-bg:#0f766e;',
		'--zsqm-btn-err-bg:#b91c1c;',
		'--zsqm-btn-on-solid:#ffffff;',
		'--zsqm-qbar-ok:#34d399;',
		'--zsqm-qbar-err:#f87171;'
	].join('');

	return [
		'.zsqm-wrap, .zsqm-modal { ' + lightTokens + ' color-scheme: light; font-family: -apple-system, BlinkMacSystemFont, "PingFang SC", "Microsoft YaHei", sans-serif; }',
		'@media (prefers-color-scheme: dark) { :root:not([data-darkmode="false"]):not([data-argon-mode="light"]) .zsqm-wrap, :root:not([data-darkmode="false"]):not([data-argon-mode="light"]) .zsqm-modal { ' + darkTokens + ' color-scheme: dark; } }',
		':root[data-darkmode="true"] .zsqm-wrap, :root[data-darkmode="true"] .zsqm-modal, :root[data-argon-mode="dark"] .zsqm-wrap, :root[data-argon-mode="dark"] .zsqm-modal, body.dark .zsqm-wrap, body.dark .zsqm-modal, .dark-mode .zsqm-wrap, .dark-mode .zsqm-modal { ' + darkTokens + ' color-scheme: dark; }',
		'.zsqm-wrap { background:transparent; color:var(--zsqm-text); margin-bottom:18px; }',
		'.zsqm-wrap a, .zsqm-modal a { color:var(--zsqm-accent-text); text-decoration:none; }',
		'.zsqm-wrap a:hover, .zsqm-modal a:hover { text-decoration:underline; }',
		'.zsqm-wrap label, .zsqm-modal label { color:inherit; }',
		'.zsqm-hero { display:flex; flex-wrap:wrap; align-items:center; justify-content:space-between; gap:10px 12px; padding:11px 15px; border-radius:12px; background:var(--zsqm-surface); color:var(--zsqm-text); border:1px solid var(--zsqm-border); margin-bottom:14px; }',
		'@media (max-width: 760px) { .zsqm-hero { padding:10px 12px; gap:8px; } .zsqm-hero-title { font-size:15px !important; gap:6px !important; } .zsqm-pill { font-size:11.5px !important; padding:2px 8px !important; } }',
		'.zsqm-alertbar { margin:0 0 12px; padding:9px 14px; border-radius:10px; border:1px solid var(--zsqm-warn-border); background:var(--zsqm-warn-bg); color:var(--zsqm-warn-fg); display:flex; flex-direction:column; gap:4px; font-size:12.5px; }',
		'.zsqm-alertbar-item { display:flex; gap:6px; align-items:flex-start; line-height:1.5; }',
		'.zsqm-alertbar-head { display:flex; flex-wrap:wrap; align-items:center; justify-content:space-between; gap:8px; }',
		'.zsqm-alert-history-row { display:flex; flex-wrap:wrap; align-items:flex-start; justify-content:space-between; gap:8px 12px; padding:9px 0; border:0; border-bottom:1px solid var(--zsqm-border-soft); border-radius:0; background:transparent; color:var(--zsqm-text); font-size:12.5px; line-height:1.55; }',
		'.zsqm-alert-history-row.is-active { border-bottom-color:var(--zsqm-warn-border); border-left:2px solid var(--zsqm-warn-fg); padding-left:9px; }',
		'.zsqm-alert-history-main { flex:1 1 320px; min-width:0; }',
		'.zsqm-alert-history-msg { font-weight:600; color:var(--zsqm-text); }',
		'.zsqm-alert-history-meta { margin-top:2px; font-size:12px; color:var(--zsqm-text-muted); }',
		'.zsqm-guide { display:flex; flex-wrap:wrap; align-items:center; justify-content:space-between; gap:12px; margin:0 0 14px; padding:13px 16px; border-radius:12px; border:1px solid var(--zsqm-info-border); background:var(--zsqm-info-bg); color:var(--zsqm-info-fg); }',
		'.zsqm-guide.is-warn { border-color:var(--zsqm-warn-border); background:var(--zsqm-warn-bg); color:var(--zsqm-warn-fg); }',
		'.zsqm-guide-main { flex:1 1 320px; min-width:0; }',
		'.zsqm-guide-title { font-size:14px; font-weight:700; margin-bottom:4px; }',
		'.zsqm-guide-desc { font-size:12.5px; line-height:1.65; }',
		'.zsqm-guide-steps { display:flex; flex-direction:column; gap:12px; }',
		'.zsqm-guide-step { display:flex; flex-direction:column; gap:8px; padding:12px 14px; border:1px solid var(--zsqm-border-soft); border-radius:10px; background:var(--zsqm-surface-alt); color:var(--zsqm-text); }',
		'.zsqm-guide-step-h { font-size:13px; font-weight:700; color:var(--zsqm-text); }',
		'.zsqm-guide-note { font-size:12.5px; line-height:1.65; color:var(--zsqm-text-muted); }',
		'.zsqm-guide-calc { display:flex; flex-wrap:wrap; align-items:flex-end; gap:10px; }',
		'.zsqm-guide-summary { font-size:12.5px; line-height:1.6; color:var(--zsqm-text-sec); font-variant-numeric:tabular-nums; }',
		'.zsqm-guide-err { display:none; padding:8px 10px; border-radius:8px; border:1px solid var(--zsqm-err-border); background:var(--zsqm-err-bg); color:var(--zsqm-err-fg); font-size:12.5px; line-height:1.5; }',
		'.zsqm-guide-ok { padding:8px 10px; border-radius:8px; border:1px solid var(--zsqm-ok-border); background:var(--zsqm-ok-bg); color:var(--zsqm-ok-fg); font-size:12.5px; line-height:1.5; }',
		'.zsqm-audit-list { display:flex; flex-direction:column; gap:10px; }',
		'.zsqm-audit-row { display:grid; grid-template-columns:minmax(190px, 1.05fr) minmax(0, 2fr) auto; gap:12px; align-items:start; padding:12px 14px; border:1px solid var(--zsqm-border); border-radius:10px; background:var(--zsqm-surface); color:var(--zsqm-text); }',
		'.zsqm-audit-row.is-rollback { border-color:var(--zsqm-warn-border); background:var(--zsqm-warn-bg); color:var(--zsqm-warn-fg); }',
		'.zsqm-audit-head { display:flex; flex-wrap:wrap; align-items:center; gap:6px; margin-bottom:5px; }',
		'.zsqm-audit-time { font-size:12px; color:var(--zsqm-text-muted); font-variant-numeric:tabular-nums; }',
		'.zsqm-audit-detail { font-size:12px; color:var(--zsqm-text-muted); line-height:1.55; word-break:break-all; }',
		'.zsqm-audit-changes { display:flex; flex-direction:column; gap:5px; min-width:0; }',
		'.zsqm-audit-change { display:flex; flex-wrap:wrap; align-items:baseline; gap:4px 6px; padding:5px 8px; border-radius:7px; background:var(--zsqm-surface-alt); border:1px solid var(--zsqm-border-soft); color:var(--zsqm-text); font-size:12px; line-height:1.5; }',
		'.zsqm-audit-k { font-weight:700; color:var(--zsqm-text); word-break:break-all; }',
		'.zsqm-audit-v { font-family:ui-monospace,SFMono-Regular,Menlo,Consolas,monospace; font-size:12px; word-break:break-all; }',
		'.zsqm-audit-old { color:var(--zsqm-text-muted); text-decoration:line-through; }',
		'.zsqm-audit-new { color:var(--zsqm-ok-fg); font-weight:600; }',
		'.zsqm-audit-actions { display:flex; flex-direction:column; align-items:flex-end; gap:6px; }',
		'@media (max-width: 780px) { .zsqm-audit-row { grid-template-columns:1fr; } .zsqm-audit-actions { align-items:flex-start; flex-direction:row; flex-wrap:wrap; } }',
		'.zsqm-modal input[type="number"] { width:150px; }',
		'.zsqm-feedback { display:flex; align-items:flex-start; gap:8px; margin:0 0 12px; padding:9px 12px; border-radius:10px; border:1px solid var(--zsqm-info-border); background:var(--zsqm-info-bg); color:var(--zsqm-info-fg); font-size:12.5px; line-height:1.5; }',
		'.zsqm-feedback.is-ok { border-color:var(--zsqm-ok-border); background:var(--zsqm-ok-bg); color:var(--zsqm-ok-fg); }',
		'.zsqm-feedback.is-warn { border-color:var(--zsqm-warn-border); background:var(--zsqm-warn-bg); color:var(--zsqm-warn-fg); }',
		'.zsqm-feedback.is-err { border-color:var(--zsqm-err-border); background:var(--zsqm-err-bg); color:var(--zsqm-err-fg); }',
		'.zsqm-feedback-glyph { flex:0 0 auto; font-weight:700; }',
		'.zsqm-feedback-body { flex:1 1 auto; min-width:0; }',
		'.zsqm-feedback-title { font-weight:600; }',
		'.zsqm-feedback-detail { margin-top:2px; font-size:12px; opacity:0.92; word-break:break-word; }',
		'.zsqm-feedback-ts { flex:0 0 auto; font-size:12px; opacity:0.8; font-variant-numeric:tabular-nums; margin-top:1px; }',
		'.zsqm-feedback-close { flex:0 0 auto; border:none !important; background:transparent !important; color:inherit !important; cursor:pointer; font-size:15px; line-height:1.1; padding:0 2px !important; min-height:0 !important; opacity:0.75; }',
		'.zsqm-feedback-close:hover { opacity:1; }',
		'.zsqm-feedback-action { flex:0 0 auto; align-self:center; }',
		'.zsqm-freshness { display:inline-flex; align-items:center; gap:5px; font-size:11.5px; color:var(--zsqm-text-muted); white-space:nowrap; font-variant-numeric:tabular-nums; }',
		'.zsqm-freshness::before { content:""; width:6px; height:6px; border-radius:50%; background:var(--zsqm-text-muted); display:inline-block; }',
		'.zsqm-freshness.is-paused { color:var(--zsqm-warn-fg); }',
		'.zsqm-freshness.is-paused::before { background:var(--zsqm-warn-fg); }',
		'.zsqm-freshness.is-err { color:var(--zsqm-err-fg); }',
		'.zsqm-freshness.is-err::before { background:var(--zsqm-err-fg); }',
		'.zsqm-drill-toolbar { display:flex; flex-wrap:wrap; align-items:flex-end; gap:10px; margin-bottom:12px; }',
		'.zsqm-drill-field { display:flex; flex-direction:column; gap:4px; font-size:12px; color:var(--zsqm-text-muted); font-weight:600; min-width:0; }',
		'.zsqm-drill-field select, .zsqm-drill-field input { min-width:150px; font-weight:400; }',
		'.zsqm-drill-field.zsqm-drill-grow { flex:1 1 220px; }',
		'.zsqm-drill-field.zsqm-drill-grow input { width:100%; }',
		'.zsqm-drill-actions { display:flex; flex-wrap:wrap; gap:8px; align-items:center; margin-left:auto; }',
		'.zsqm-drill-empty { padding:16px 14px; border:1px dashed var(--zsqm-border); border-radius:10px; background:var(--zsqm-surface-alt); color:var(--zsqm-text-muted); font-size:12.5px; line-height:1.8; }',
		'.zsqm-drill-empty strong { color:var(--zsqm-text); }',
		'.zsqm-drill-table-wrap { width:100%; overflow-x:auto; -webkit-overflow-scrolling:touch; }',
		'.zsqm-drill-table { min-width:860px; }',
		'.zsqm-drill-table th { vertical-align:bottom; }',
		'.zsqm-drill-table th.is-snap-col { min-width:150px; }',
		'.zsqm-drill-col-head { display:flex; flex-direction:column; gap:3px; align-items:flex-start; }',
		'.zsqm-drill-col-name { font-size:12px; font-weight:700; color:var(--zsqm-text); word-break:break-word; }',
		'.zsqm-drill-col-sub { font-size:12px; color:var(--zsqm-text-muted); font-weight:400; font-variant-numeric:tabular-nums; white-space:nowrap; }',
		'.zsqm-drill-metric { min-width:150px; font-weight:600; color:var(--zsqm-text-sec); }',
		'.zsqm-drill-metric-hint { display:block; margin-top:2px; font-weight:400; font-size:11.5px; line-height:1.5; color:var(--zsqm-text-muted); white-space:normal; }',
		'.zsqm-drill-cell { display:flex; flex-direction:column; gap:3px; align-items:flex-start; font-variant-numeric:tabular-nums; }',
		'.zsqm-drill-cell-main { font-weight:600; color:var(--zsqm-text); }',
		'.zsqm-drill-cell-sub { font-size:11.5px; color:var(--zsqm-text-muted); font-weight:400; line-height:1.5; }',
		'.zsqm-drill-cell.is-changed { background:var(--zsqm-info-bg); }',
		'.zsqm-miniq { display:flex; width:118px; height:8px; border-radius:999px; overflow:hidden; background:var(--zsqm-bar-track); }',
		'.zsqm-miniq > span { display:block; height:100%; }',
		'.zsqm-delta { display:inline-flex; align-items:center; gap:3px; padding:1px 7px; border-radius:999px; font-size:11.5px; font-weight:600; border:1px solid var(--zsqm-neutral-border); background:var(--zsqm-neutral-bg); color:var(--zsqm-neutral-fg); font-variant-numeric:tabular-nums; white-space:nowrap; }',
		'.zsqm-delta.is-good { border-color:var(--zsqm-ok-border); background:var(--zsqm-ok-bg); color:var(--zsqm-ok-fg); }',
		'.zsqm-delta.is-bad { border-color:var(--zsqm-err-border); background:var(--zsqm-err-bg); color:var(--zsqm-err-fg); }',
		'.zsqm-drill-pick { display:inline-flex; align-items:center; gap:5px; font-size:12px; color:var(--zsqm-text-sec); cursor:pointer; }',
		'.zsqm-wrap .cbi-button:focus-visible, .zsqm-wrap input:focus-visible, .zsqm-wrap select:focus-visible, .zsqm-wrap textarea:focus-visible, .zsqm-wrap a:focus-visible, .zsqm-wrap .zsqm-tab:focus-visible, .zsqm-modal .cbi-button:focus-visible, .zsqm-modal input:focus-visible, .zsqm-modal select:focus-visible, .zsqm-modal textarea:focus-visible { outline:2px solid var(--zsqm-accent); outline-offset:2px; }',
		'.zsqm-glossary { margin-top:14px; padding:0; border:1px solid var(--zsqm-border); border-radius:12px; background:var(--zsqm-surface); color:var(--zsqm-text); }',
		'.zsqm-glossary summary { cursor:pointer; padding:11px 14px; font-size:13px; font-weight:700; color:var(--zsqm-text); }',
		'.zsqm-glossary summary:focus-visible { outline:2px solid var(--zsqm-accent); outline-offset:-2px; border-radius:12px; }',
		'.zsqm-glossary-grid { display:grid; grid-template-columns:repeat(auto-fit,minmax(min(260px,100%),1fr)); gap:8px 14px; padding:0 14px 14px; }',
		'.zsqm-glossary-item { font-size:12.5px; line-height:1.65; color:var(--zsqm-text-sec); }',
		'.zsqm-glossary-item strong { color:var(--zsqm-text); }',
		'@media (prefers-reduced-motion: reduce) { .zsqm-wrap *, .zsqm-modal * { scroll-behavior:auto !important; } }',
		'@media (max-width: 760px) { .zsqm-drill-actions { margin-left:0; } .zsqm-drill-field, .zsqm-drill-field select, .zsqm-drill-field input { width:100%; } }',
		'.zsqm-hero-title { font-size:17px; font-weight:700; letter-spacing:0.2px; display:flex; flex-wrap:wrap; align-items:center; gap:10px; color:var(--zsqm-text); }',
		'.zsqm-pill { display:inline-flex; align-items:center; gap:5px; padding:3px 10px; border-radius:999px; font-size:12px; font-weight:600; }',
		'.zsqm-pill-ok { background:transparent; color:var(--zsqm-text-sec); border-color:transparent; padding-left:0; padding-right:0; }',
		'.zsqm-pill-warn { background:var(--zsqm-warn-bg); color:var(--zsqm-warn-fg); border:1px solid var(--zsqm-warn-border); }',
		'.zsqm-pill-off { background:transparent; color:var(--zsqm-text-muted); border-color:transparent; padding-left:0; padding-right:0; }',
		'.zsqm-pill-click { cursor:pointer; }',
		'.zsqm-pill-click:hover { opacity:0.86;  }',
		'.zsqm-db-card { display:flex; flex-wrap:wrap; align-items:center; justify-content:space-between; gap:12px; padding:4px 0 12px; border:0; border-bottom:1px solid var(--zsqm-border-soft); border-radius:0; background:transparent; margin-bottom:14px; }',
		'.zsqm-db-card-main { display:flex; align-items:center; gap:12px; min-width:0; flex:1 1 280px; }',
		'.zsqm-db-icon-box { width:40px; height:40px; border-radius:10px; display:inline-flex; align-items:center; justify-content:center; flex-shrink:0; border:1px solid var(--zsqm-border); background:var(--zsqm-surface); color:var(--zsqm-text-muted); }',
		'.zsqm-db-icon-box.is-ok { background:var(--zsqm-ok-bg); border-color:var(--zsqm-ok-border); color:var(--zsqm-ok-fg); }',
		'.zsqm-db-icon-box.is-warn { background:var(--zsqm-warn-bg); border-color:var(--zsqm-warn-border); color:var(--zsqm-warn-fg); }',
		'.zsqm-db-icon-box.is-err { background:var(--zsqm-err-bg); border-color:var(--zsqm-err-border); color:var(--zsqm-err-fg); }',
		'.zsqm-btn-icon { display:inline-flex !important; align-items:center; gap:5px; }',
		'.zsqm-inline-meta { display:inline-flex; align-items:center; gap:4px; vertical-align:middle; }',
		'.zsqm-nav { display:grid; grid-template-columns:repeat(4,minmax(0,1fr)); gap:10px; margin-bottom:16px; }',
		'@media (max-width: 760px) { .zsqm-nav { grid-template-columns:repeat(2,minmax(0,1fr)); gap:8px; } }',
		'.zsqm-tab { cursor:pointer; padding:11px 13px; border-radius:12px; background:var(--zsqm-surface); color:var(--zsqm-text); border:1.5px solid var(--zsqm-border); display:flex; flex-direction:column; gap:3px; min-height:82px; box-sizing:border-box; }',
		'.zsqm-tab:hover { background:var(--zsqm-surface-hover); color:var(--zsqm-text); border-color:var(--zsqm-accent-border);  }',
		'.zsqm-tab.is-active { background:var(--zsqm-surface-active); color:var(--zsqm-text); border-color:var(--zsqm-accent); }',
		'.zsqm-tab-head { font-size:13.5px; font-weight:700; color:var(--zsqm-text); display:flex; justify-content:space-between; align-items:center; gap:4px 8px; flex-wrap:wrap; }',
		'.zsqm-tab-title { line-height:1.35; min-width:0; overflow-wrap:anywhere; }',
		'.zsqm-tab-badge { white-space:nowrap; flex:0 0 auto; }',
		'.zsqm-tab-meta { font-size:12px; color:var(--zsqm-text-muted); white-space:nowrap; overflow:hidden; text-overflow:ellipsis; line-height:1.4; }',
		'.zsqm-kpis { display:grid; grid-template-columns:repeat(4,minmax(0,1fr)); gap:12px; margin-bottom:14px; }',
		'@media (max-width: 1180px) { .zsqm-kpis { grid-template-columns:repeat(2,minmax(0,1fr)); } }',
		'@media (max-width: 640px) { .zsqm-kpis { grid-template-columns:1fr; gap:10px; } }',
		'.zsqm-card { background:var(--zsqm-surface); color:var(--zsqm-text); border:1px solid var(--zsqm-border); border-radius:12px; padding:15px 16px; }',
		'.zsqm-kpi-lbl { font-size:12px; color:var(--zsqm-text-muted); font-weight:600; margin-bottom:6px; }',
		'.zsqm-kpi-val { font-size:19px; font-weight:700; color:var(--zsqm-text); line-height:1.25; }',
		'.zsqm-kpi-foot { font-size:12px; color:var(--zsqm-text-muted); margin-top:6px; line-height:1.55; }',
		'.zsqm-sec-hd { display:flex; flex-wrap:wrap; align-items:center; justify-content:space-between; gap:8px; margin-bottom:12px; }',
		'.zsqm-sec-title { font-size:14.5px; font-weight:700; color:var(--zsqm-text); }',
		'.zsqm-qrow { display:grid; grid-template-columns:172px 1fr 100px 92px; align-items:center; gap:10px; padding:7px 6px; border-radius:6px; background:var(--zsqm-surface); color:var(--zsqm-text); border-bottom:1px dashed var(--zsqm-border-soft); font-size:12.5px; }',
		'.zsqm-qrow:last-child { border-bottom:none; }',
		'.zsqm-bar-bg { height:9px; border-radius:999px; background:var(--zsqm-bar-track); overflow:hidden; }',
		'.zsqm-bar-fill { height:100%; border-radius:999px; }',
		'.zsqm-chips { display:flex; flex-wrap:wrap; gap:8px; }',
		'.zsqm-chip { display:inline-flex; align-items:center; gap:6px; padding:5px 10px; border-radius:8px; font-size:12px; background:var(--zsqm-surface-subtle); color:var(--zsqm-text); border:1px solid var(--zsqm-border); }',
		'.zsqm-appico { display:inline-block; width:16px; height:16px; flex:0 0 16px; border-radius:3px; background-repeat:no-repeat; }',
		'.zsqm-chip-cust { background:var(--zsqm-warn-bg); color:var(--zsqm-warn-fg); border-color:var(--zsqm-warn-border); }',
		'.zsqm-chip-cat { display:inline-flex; align-items:center; gap:5px; padding:4px 9px; border-radius:6px; background:var(--zsqm-surface); color:var(--zsqm-text); border:1px solid var(--zsqm-border); font-size:12px; cursor:pointer; }',
		'.zsqm-chip-app { display:inline-flex; align-items:center; gap:5px; padding:4px 9px; border-radius:6px; background:var(--zsqm-info-bg); color:var(--zsqm-info-fg); border:1px solid var(--zsqm-info-border); font-size:12px; cursor:pointer; }',
		'.zsqm-mac-layout { display:grid; grid-template-columns:300px 1fr; gap:14px; align-items:start; }',
		'@media (max-width: 920px) { .zsqm-mac-layout { grid-template-columns:1fr; } .zsqm-qrow { grid-template-columns:135px 1fr 84px; } .zsqm-qrow > :nth-child(4) { display:none; } }',
		'.zsqm-dev-item:hover { background:var(--zsqm-surface-hover); color:var(--zsqm-text); border-color:var(--zsqm-accent-border); }',
		'.zsqm-dev-item.is-selected { background:var(--zsqm-surface-active); color:var(--zsqm-text); }',
		'.zsqm-pie-grid { display:grid; grid-template-columns:220px 1fr; gap:18px; align-items:center; }',
		'@media (max-width: 680px) { .zsqm-pie-grid { grid-template-columns:1fr; justify-items:center; } }',
		'.zsqm-legend-row { display:flex; align-items:center; justify-content:space-between; gap:8px; padding:6px 8px; border-radius:8px; font-size:12.5px; background:var(--zsqm-surface); color:var(--zsqm-text); }',
		'.zsqm-legend-row:nth-child(odd) { background:var(--zsqm-surface-alt); color:var(--zsqm-text); }',
		'.zsqm-legend-click { cursor:pointer; border-radius:8px; padding:6px 8px; }',
		'.zsqm-legend-click:hover { background:var(--zsqm-surface-hover); color:var(--zsqm-text); }',
		'.zsqm-badge { display:inline-flex; align-items:center; gap:4px; padding:2px 7px; border-radius:6px; font-size:11px; font-weight:600; }',
		'.zsqm-b-vip { background:var(--zsqm-neutral-bg); color:var(--zsqm-text-sec); border:1px solid var(--zsqm-border-soft); }',
		'.zsqm-b-low { background:var(--zsqm-warn-bg); color:var(--zsqm-warn-fg); border:1px solid var(--zsqm-warn-border); }',
		'.zsqm-b-blk { background:var(--zsqm-err-bg); color:var(--zsqm-err-fg); border:1px solid var(--zsqm-err-border); }',
		'.zsqm-b-p2p { background:var(--zsqm-purple-bg); color:var(--zsqm-purple-fg); border:1px solid var(--zsqm-purple-border); }',
		'.zsqm-tag { display:inline-flex; align-items:center; gap:4px; padding:2px 7px; border-radius:5px; font-size:12px; font-weight:600; }',
		'.zsqm-tag-ok { background:var(--zsqm-neutral-bg); color:var(--zsqm-text-sec); border:1px solid var(--zsqm-border-soft); }',
		'.zsqm-tag-warn { background:var(--zsqm-warn-bg); color:var(--zsqm-warn-fg); border:1px solid var(--zsqm-warn-border); }',
		'.zsqm-tag-err { background:var(--zsqm-err-bg); color:var(--zsqm-err-fg); border:1px solid var(--zsqm-err-border); }',
		'.zsqm-tag-info { background:var(--zsqm-info-bg); color:var(--zsqm-info-fg); border:1px solid var(--zsqm-info-border); }',
		'.zsqm-tag-purple { background:var(--zsqm-purple-bg); color:var(--zsqm-purple-fg); border:1px solid var(--zsqm-purple-border); }',
		'.zsqm-tag-teal { background:var(--zsqm-teal-bg); color:var(--zsqm-teal-fg); border:1px solid var(--zsqm-teal-border); }',
		'.zsqm-tag-neutral { background:var(--zsqm-neutral-bg); color:var(--zsqm-neutral-fg); border:1px solid var(--zsqm-neutral-border); }',
		'.zsqm-subpanel { padding:10px 0 2px; border:0; border-top:1px solid var(--zsqm-border-soft); border-radius:0; background:transparent; color:var(--zsqm-text); }',
		'.zsqm-callout-warn { display:flex; flex-wrap:wrap; gap:12px; padding:9px 12px; border-radius:8px; background:var(--zsqm-warn-bg); color:var(--zsqm-warn-fg); border:1px solid var(--zsqm-warn-border); font-size:12px; }',
		'.zsqm-unmanaged { padding:9px 12px; border-radius:10px; background:var(--zsqm-surface-alt); color:var(--zsqm-text-sec); border:1px dashed var(--zsqm-border); margin-bottom:10px; display:flex; align-items:center; gap:8px; flex-wrap:wrap; }',
		'.zsqm-svg-lbl { fill:var(--zsqm-text-muted); }',
		'.zsqm-svg-val { fill:var(--zsqm-text); }',
		'.zsqm-text-accent { color:var(--zsqm-accent-text); }',
		'.zsqm-text-teal { color:var(--zsqm-teal); }',
		'.zsqm-text-ok { color:var(--zsqm-text-sec); }',
		'.zsqm-text-err { color:var(--zsqm-err-fg); }',
		'.zsqm-text-sec { color:var(--zsqm-text-sec); }',
		'.zsqm-textarea { width:100%; min-height:240px; font-family:ui-monospace,SFMono-Regular,Menlo,Consolas,monospace; font-size:12.5px; line-height:1.55; padding:12px; border-radius:10px; background:var(--zsqm-input-bg); color:var(--zsqm-text); border:1px solid var(--zsqm-border); box-sizing:border-box; }',
		'.zsqm-btn-row { display:flex; flex-wrap:wrap; gap:8px; align-items:center; }',
	'.zsqm-table-wrap { width:100%; overflow-x:auto; -webkit-overflow-scrolling:touch; }',
	'.zsqm-table { width:100%; border-collapse:collapse; font-size:13px; color:var(--zsqm-text); }',
	'.zsqm-table th { text-align:left; padding:8px 10px; background:var(--zsqm-surface); color:var(--zsqm-text-muted); border-bottom:1.5px solid var(--zsqm-border); font-weight:600; white-space:normal; }',
	'.zsqm-table td { padding:8px 10px; background:transparent; color:var(--zsqm-text); border-bottom:1px solid var(--zsqm-border-soft); vertical-align:middle; white-space:normal; }',
	/* Sortable column headers */
	'.zsqm-sort-th { cursor:pointer; user-select:none; white-space:nowrap; }',
	'.zsqm-sort-th:hover { color:var(--zsqm-accent); background:var(--zsqm-surface-hover); }',
	'.zsqm-sort-th:focus-visible { outline:2px solid var(--zsqm-accent); outline-offset:-2px; }',
	'.zsqm-sort-label { display:inline-block; vertical-align:middle; }',
	'.zsqm-sort-arrow { display:inline-block; margin-left:4px; font-size:9px; vertical-align:middle; color:var(--zsqm-accent); }',
	'.zsqm-sort-th.is-sorted { color:var(--zsqm-accent); }',
	/* The live flow table is long: keep its header pinned while the
	 * operator scrolls the rows. */
	'.zsqm-flows-scroll { max-height:560px; overflow-y:auto; }',
	'.zsqm-flows-scroll .zsqm-table th { position:sticky; top:0; z-index:2; background:var(--zsqm-surface); }',
		'.zsqm-flow-ep-col { min-width:160px; max-width:320px; }',
		'.zsqm-flow-ep { font-family:ui-monospace,SFMono-Regular,Menlo,Consolas,monospace; font-size:12px; line-height:1.4; white-space:normal; word-break:break-all; overflow-wrap:anywhere; }',
		'.zsqm-hist-bar { display:flex; flex-wrap:wrap; align-items:center; justify-content:space-between; gap:10px; margin-bottom:14px; }',
		'.zsqm-date-in { padding:4px 8px; border-radius:6px; border:1px solid var(--zsqm-border); font-size:12.5px; background-color:var(--zsqm-input-bg); color:var(--zsqm-text); height:auto; min-height:30px; line-height:1.4; margin:0; max-width:100%; min-width:0; box-sizing:border-box; }',
		'.zsqm-day-strip { display:flex; flex-wrap:wrap; gap:6px; margin-top:8px; }',
		'.zsqm-day-pill { cursor:pointer; padding:4px 8px; border-radius:8px; border:1px solid var(--zsqm-border); background:var(--zsqm-surface-subtle); color:var(--zsqm-text); font-size:11.5px; display:inline-flex; gap:6px; align-items:center; }',
		'.zsqm-day-pill:hover { border-color:var(--zsqm-accent); background:var(--zsqm-surface-hover); color:var(--zsqm-text); }',
		'.zsqm-cat-grid { display:grid; grid-template-columns:repeat(auto-fill,minmax(min(175px,100%),1fr)); gap:8px; margin-top:12px; }',
		'.zsqm-cat-tile { padding:9px 11px; border:0; border-bottom:1px solid var(--zsqm-border-soft); border-radius:0; background:transparent; color:var(--zsqm-text); cursor:pointer; }',
		'.zsqm-cat-tile:hover { background:var(--zsqm-surface-hover); color:var(--zsqm-text); }',
		'.zsqm-ctl-grid { display:grid; grid-template-columns:repeat(auto-fit,minmax(min(360px,100%),1fr)); gap:0 24px; margin-top:6px; }',
		'.zsqm-ctl-card { padding:12px 0 14px; border:0; border-top:1px solid var(--zsqm-border-soft); border-radius:0; background:transparent; color:var(--zsqm-text); display:flex; flex-direction:column; gap:8px; }',
		'.zsqm-qbar { height:6px; border-radius:999px; background:var(--zsqm-bar-track); overflow:hidden; margin-top:4px; }',
		'.zsqm-qbar-fill { height:100%; border-radius:999px; }',
		'.zsqm-muted { color:var(--zsqm-text-muted); font-size:12.5px; line-height:1.55; }',
		'.zsqm-wrap .cbi-button, .zsqm-modal .cbi-button { background:var(--zsqm-surface-subtle) !important; color:var(--zsqm-text) !important; border:1px solid var(--zsqm-border) !important; border-radius:7px; padding:6px 12px; height:auto; min-height:32px; line-height:1.35; font-size:13px; font-weight:600; text-transform:none; }',
		'.zsqm-wrap .cbi-button:not(.cbi-button-action):not(.cbi-button-add):not(.cbi-button-apply):not(.cbi-button-save):not(.cbi-button-positive):not(.cbi-button-remove):not(.cbi-button-negative):hover, .zsqm-modal .cbi-button:not(.cbi-button-action):not(.cbi-button-add):not(.cbi-button-apply):not(.cbi-button-save):not(.cbi-button-positive):not(.cbi-button-remove):not(.cbi-button-negative):hover { background:var(--zsqm-surface-hover) !important; color:var(--zsqm-text) !important; border-color:var(--zsqm-accent-border) !important; }',
		'.zsqm-wrap .cbi-button.cbi-button-action, .zsqm-modal .cbi-button.cbi-button-action, .zsqm-wrap .cbi-button.cbi-button-add, .zsqm-modal .cbi-button.cbi-button-add { background:var(--zsqm-btn-pri-bg) !important; color:var(--zsqm-btn-on-solid) !important; border-color:var(--zsqm-btn-pri-bg) !important; }',
		'.zsqm-wrap .cbi-button.cbi-button-apply, .zsqm-modal .cbi-button.cbi-button-apply, .zsqm-wrap .cbi-button.cbi-button-save, .zsqm-modal .cbi-button.cbi-button-save, .zsqm-wrap .cbi-button.cbi-button-positive, .zsqm-modal .cbi-button.cbi-button-positive { background:var(--zsqm-btn-ok-bg) !important; color:var(--zsqm-btn-on-solid) !important; border-color:var(--zsqm-btn-ok-bg) !important; }',
		'.zsqm-wrap .cbi-button.cbi-button-remove, .zsqm-modal .cbi-button.cbi-button-remove, .zsqm-wrap .cbi-button.cbi-button-negative, .zsqm-modal .cbi-button.cbi-button-negative { background:var(--zsqm-btn-err-bg) !important; color:var(--zsqm-btn-on-solid) !important; border-color:var(--zsqm-btn-err-bg) !important; }',
		'.zsqm-wrap .cbi-button.cbi-button-action:hover, .zsqm-modal .cbi-button.cbi-button-action:hover, .zsqm-wrap .cbi-button.cbi-button-add:hover, .zsqm-modal .cbi-button.cbi-button-add:hover, .zsqm-wrap .cbi-button.cbi-button-apply:hover, .zsqm-modal .cbi-button.cbi-button-apply:hover, .zsqm-wrap .cbi-button.cbi-button-save:hover, .zsqm-modal .cbi-button.cbi-button-save:hover, .zsqm-wrap .cbi-button.cbi-button-positive:hover, .zsqm-modal .cbi-button.cbi-button-positive:hover, .zsqm-wrap .cbi-button.cbi-button-remove:hover, .zsqm-modal .cbi-button.cbi-button-remove:hover, .zsqm-wrap .cbi-button.cbi-button-negative:hover, .zsqm-modal .cbi-button.cbi-button-negative:hover { filter:brightness(0.92); color:var(--zsqm-btn-on-solid) !important; }',
		'.zsqm-wrap .zsqm-btn-sm, .zsqm-modal .zsqm-btn-sm { min-width:auto !important; width:auto !important; height:auto !important; min-height:0 !important; line-height:1.35 !important; padding:4px 10px !important; font-size:12px !important; white-space:nowrap; }',
		'.zsqm-wrap input.cbi-input-text, .zsqm-wrap select.cbi-input-select, .zsqm-modal input:not([type="checkbox"]):not([type="radio"]):not(.cbi-button), .zsqm-modal select, .zsqm-modal textarea { background-color:var(--zsqm-input-bg); color:var(--zsqm-text); border:1px solid var(--zsqm-border); border-radius:6px; padding:5px 8px; height:auto; min-height:32px; line-height:1.4; max-width:100%; min-width:0; box-sizing:border-box; }',
		'.zsqm-wrap select.cbi-input-select, .zsqm-modal select, .zsqm-field select { background-color:var(--zsqm-input-bg) !important; background-image:url("data:image/svg+xml,%3Csvg xmlns=\'http://www.w3.org/2000/svg\' width=\'12\' height=\'12\' viewBox=\'0 0 12 12\'%3E%3Cpath fill=\'%2364748b\' d=\'M2.5 4.5 6 8l3.5-3.5z\'/%3E%3C/svg%3E") !important; background-repeat:no-repeat !important; background-position:right 8px center !important; background-size:12px 12px !important; padding:5px 28px 5px 8px !important; min-height:32px; height:auto !important; line-height:1.4 !important; appearance:none; -webkit-appearance:none; }',
		'.zsqm-wrap select option, .zsqm-modal select option { background-color:var(--zsqm-surface); color:var(--zsqm-text); }',
		'.zsqm-wrap input[type="checkbox"], .zsqm-modal input[type="checkbox"], .zsqm-wrap input[type="radio"], .zsqm-modal input[type="radio"] { width:15px !important; height:15px !important; min-width:15px !important; min-height:15px !important; padding:0 !important; margin:0 !important; flex:0 0 auto; }',
		'#modal_overlay > .modal.zsqm-modal { display:flex; flex-direction:column; align-items:stretch; flex-wrap:nowrap; width:min(680px, calc(100% - 1rem)); max-width:calc(100% - 1rem); max-height:none; margin:0.75rem auto; padding:14px 16px; background:var(--zsqm-surface); color:var(--zsqm-text); border:1px solid var(--zsqm-border); border-radius:10px; overflow:visible; box-sizing:border-box; }',
		'#modal_overlay > .modal.zsqm-modal-wide { width:min(880px, calc(100% - 1rem)); max-width:calc(100% - 1rem); }',
		'.zsqm-modal > h4 { flex:0 0 auto; margin:0 0 10px 0; color:var(--zsqm-text); font-size:15px; font-weight:700; line-height:1.35; }',
		'.zsqm-modal > .zsqm-modal-body, .zsqm-modal-body { flex:1 1 auto; min-height:0; min-width:0; overflow:visible; padding-right:2px; margin-bottom:0; display:flex; flex-direction:column; gap:10px; color:var(--zsqm-text); }',
		'.zsqm-modal > .zsqm-modal-foot, .zsqm-modal-foot { flex:0 0 auto; float:none; display:flex; flex-wrap:wrap; justify-content:flex-end; align-items:center; gap:8px; margin:10px 0 0 0; padding-top:10px; border-top:1px solid var(--zsqm-border-soft); }',
		'.zsqm-form-grid-2 { display:grid; grid-template-columns:repeat(2, minmax(0, 1fr)); gap:10px; }',
		'.zsqm-field { display:flex; flex-direction:column; gap:4px; min-width:0; font-size:12.5px; color:var(--zsqm-text-sec); }',
		'.zsqm-field input:not([type="checkbox"]):not([type="radio"]):not(.cbi-button), .zsqm-field select, .zsqm-field textarea { width:100%; max-width:100%; min-width:0; box-sizing:border-box; background-color:var(--zsqm-input-bg); color:var(--zsqm-text); border:1px solid var(--zsqm-border); }',
		'.zsqm-modal .zsqm-table th, .zsqm-modal .zsqm-table td { padding:7px 8px; }',
		'@media (max-width: 640px) { .zsqm-form-grid-2 { grid-template-columns:1fr; } #modal_overlay > .modal.zsqm-modal { padding:12px; max-height:none; margin:0.5rem auto; } .zsqm-modal .zsqm-table, .zsqm-modal .zsqm-table tbody { display:block; width:100%; } .zsqm-modal .zsqm-table thead { display:none; } .zsqm-modal .zsqm-table tr { display:flex; flex-wrap:wrap; align-items:center; justify-content:space-between; gap:6px 10px; padding:8px 0; border-bottom:1px solid var(--zsqm-border-soft); } .zsqm-modal .zsqm-table td { display:block; padding:0; border-bottom:none; white-space:normal !important; } }',
		'.zsqm-b-info { background:var(--zsqm-info-bg); color:var(--zsqm-info-fg); border:1px solid var(--zsqm-info-border); }',
		'.zsqm-mac-layout { grid-template-columns:352px minmax(0,1fr); }',
		'.zsqm-dev-toolbar { display:flex; flex-direction:column; gap:8px; margin:0 0 10px; }',
		'.zsqm-dev-search { position:relative; display:flex; align-items:center; }',
		'.zsqm-dev-search-ico { position:absolute; left:10px; display:inline-flex; color:var(--zsqm-text-muted); pointer-events:none; }',
		'.zsqm-dev-search-input { width:100%; box-sizing:border-box; border:1px solid var(--zsqm-border-soft) !important; background:var(--zsqm-surface-alt) !important; color:var(--zsqm-text) !important; border-radius:8px !important; padding:7px 10px 7px 32px !important; min-height:34px !important; font-size:12.5px !important; }',
		'.zsqm-dev-search-input:focus { border-color:var(--zsqm-accent-border) !important; background:var(--zsqm-surface) !important; }',
		'.zsqm-dev-filters { display:flex; align-items:center; gap:6px; flex-wrap:wrap; }',
		'.zsqm-dev-filter { border:1px solid transparent !important; background:var(--zsqm-surface-subtle) !important; color:var(--zsqm-text-muted) !important; border-radius:999px !important; padding:3px 11px !important; min-height:26px !important; font-size:11.5px !important; font-weight:600 !important; cursor:pointer; }',
		'.zsqm-dev-filter.is-active { background:var(--zsqm-accent) !important; color:#ffffff !important; border-color:var(--zsqm-accent) !important; }',
		'.zsqm-dev-count { margin-left:auto; font-size:11.5px; color:var(--zsqm-text-muted); font-variant-numeric:tabular-nums; white-space:nowrap; }',
		'.zsqm-dev-list { display:flex; flex-direction:column; gap:0; max-height:600px; overflow-y:auto; padding:2px 4px 2px 0; }',
		'.zsqm-dev-item { position:relative; display:flex; align-items:flex-start; gap:11px; cursor:pointer; padding:10px 10px 10px 11px; border:0; border-bottom:1px solid var(--zsqm-border-soft); border-radius:0; background:transparent; color:var(--zsqm-text); }',
		'.zsqm-dev-item:hover { background:var(--zsqm-surface-hover); color:var(--zsqm-text); }',
		'.zsqm-dev-item:focus-visible { outline:2px solid var(--zsqm-accent); outline-offset:2px; }',
		'.zsqm-dev-item.is-selected { background:var(--zsqm-surface-active); color:var(--zsqm-text); border-color:var(--zsqm-accent); }',
		'.zsqm-dev-item.is-selected::before { content:""; position:absolute; left:0; top:8px; bottom:8px; width:3px; border-radius:0 3px 3px 0; background:var(--zsqm-accent); }',
		'.zsqm-dev-item.is-blocked { background:var(--zsqm-err-bg); }',
		'.zsqm-dev-item.is-blocked::before { content:""; position:absolute; left:0; top:8px; bottom:8px; width:3px; border-radius:0 3px 3px 0; background:var(--zsqm-err-fg); }',
		'.zsqm-dev-item.is-idle { opacity:.82; }',
		'.zsqm-dev-item.is-idle:hover { opacity:1; }',
		'.zsqm-dev-avatar { position:relative; width:42px; height:42px; flex:0 0 42px; border-radius:13px; display:flex; align-items:center; justify-content:center; background:var(--zsqm-info-bg); color:var(--zsqm-accent-text); border:1px solid var(--zsqm-info-border); }',
		'.zsqm-dev-item.is-all .zsqm-dev-avatar { background:var(--zsqm-accent); color:#ffffff; border-color:transparent; }',
		'.zsqm-dev-avatar.kind-tv, .zsqm-dev-avatar.kind-desktop, .zsqm-dev-avatar.kind-laptop, .zsqm-dev-avatar.kind-nas { background:var(--zsqm-purple-bg); color:var(--zsqm-purple-fg); border-color:var(--zsqm-purple-border); }',
		'.zsqm-dev-avatar.kind-camera, .zsqm-dev-avatar.kind-router, .zsqm-dev-avatar.kind-iot, .zsqm-dev-avatar.kind-printer { background:var(--zsqm-teal-bg); color:var(--zsqm-teal-fg); border-color:var(--zsqm-teal-border); }',
		'.zsqm-dev-bell { position:absolute; right:-4px; top:-4px; width:18px; height:18px; border-radius:50%; display:flex; align-items:center; justify-content:center; background:var(--zsqm-accent); color:#ffffff; border:2px solid var(--zsqm-surface); }',
		'.zsqm-dev-body { flex:1 1 auto; min-width:0; display:flex; flex-direction:column; gap:3px; }',
		'.zsqm-dev-top { display:flex; align-items:center; gap:6px; min-width:0; }',
		'.zsqm-dev-name { font-size:13px; font-weight:700; color:var(--zsqm-text); overflow:hidden; text-overflow:ellipsis; white-space:nowrap; flex:0 1 auto; min-width:0; }',
		'.zsqm-dev-status-dot { width:8px; height:8px; border-radius:50%; flex:0 0 8px; background:var(--zsqm-neutral-border); }',
		'.zsqm-dev-status-dot.is-on { background:var(--zsqm-text-sec); }',
		'.zsqm-dev-badges { display:flex; flex-wrap:wrap; gap:4px; margin-left:auto; justify-content:flex-end; }',
		'.zsqm-dev-badges .zsqm-badge { padding:1px 6px; font-size:10px; border-radius:999px; white-space:nowrap; }',
		'.zsqm-dev-sub { font-size:11px; color:var(--zsqm-text-muted); font-family:ui-monospace,SFMono-Regular,Menlo,Consolas,monospace; overflow:hidden; text-overflow:ellipsis; white-space:nowrap; }',
		'.zsqm-dev-foot { display:flex; align-items:center; justify-content:space-between; gap:8px; margin-top:2px; font-size:11px; }',
		'.zsqm-dev-rxtx { color:var(--zsqm-text-muted); font-variant-numeric:tabular-nums; overflow:hidden; text-overflow:ellipsis; white-space:nowrap; }',
		'.zsqm-dev-tot { color:var(--zsqm-text); font-variant-numeric:tabular-nums; flex-shrink:0; font-size:11.5px; }',
		'.zsqm-dev-chev { color:var(--zsqm-text-muted); opacity:.55; align-self:center; display:inline-flex; flex:0 0 auto; margin-left:-2px; }',
		'.zsqm-dev-item:hover .zsqm-dev-chev { opacity:1;  color:var(--zsqm-accent-text); }',
		'.zsqm-ico { display:block; flex:0 0 auto; }',
		'@media (max-width: 920px) { .zsqm-mac-layout { grid-template-columns:1fr; } .zsqm-dev-list { max-height:440px; } }',
		'#modal_overlay > .modal.zsqm-modal.zsqm-quick-modal { width:min(430px, calc(100% - 1.25rem)); max-width:calc(100% - 1.25rem); padding:0; border-radius:12px; border:1px solid var(--zsqm-border-soft); overflow:hidden; background:var(--zsqm-surface); }',
		'.zsqm-quick-modal > h4 { display:none !important; }',
		'.zsqm-quick-body { display:flex; flex-direction:column; color:var(--zsqm-text); }',
		'.zsqm-qp-hero { padding:18px 18px 14px; background:var(--zsqm-surface-alt); border-bottom:1px solid var(--zsqm-border-soft); }',
		'.zsqm-qp-hero-top { display:flex; align-items:flex-start; gap:13px; }',
		'.zsqm-qp-avatar { position:relative; width:64px; height:64px; flex:0 0 64px; border-radius:18px; display:flex; align-items:center; justify-content:center; background:var(--zsqm-surface); color:var(--zsqm-accent-text); border:1px solid var(--zsqm-info-border); }',
		'.zsqm-qp-avatar.kind-camera, .zsqm-qp-avatar.kind-router, .zsqm-qp-avatar.kind-iot, .zsqm-qp-avatar.kind-printer { color:var(--zsqm-teal-fg); border-color:var(--zsqm-teal-border); }',
		'.zsqm-qp-avatar.kind-tv, .zsqm-qp-avatar.kind-desktop, .zsqm-qp-avatar.kind-laptop, .zsqm-qp-avatar.kind-nas { color:var(--zsqm-purple-fg); border-color:var(--zsqm-purple-border); }',
		'.zsqm-qp-avatar-bell { position:absolute; right:-5px; top:-5px; width:22px; height:22px; border-radius:50%; display:flex; align-items:center; justify-content:center; background:var(--zsqm-accent); color:#ffffff; border:2px solid var(--zsqm-surface); }',
		'.zsqm-qp-titling { flex:1 1 auto; min-width:0; padding-top:2px; }',
		'.zsqm-qp-name { font-size:17px; font-weight:800; letter-spacing:-0.01em; color:var(--zsqm-text); overflow:hidden; text-overflow:ellipsis; white-space:nowrap; line-height:1.3; }',
		'.zsqm-qp-status { display:flex; align-items:center; gap:5px; margin-top:4px; font-size:12px; color:var(--zsqm-text-muted); }',
		'.zsqm-qp-status-dot { width:7px; height:7px; border-radius:50%; background:var(--zsqm-neutral-border); display:inline-block; }',
		'.zsqm-qp-status.is-on { color:var(--zsqm-ok-fg); }',
		'.zsqm-qp-status.is-on .zsqm-qp-status-dot { background:var(--zsqm-ok-fg); }',
		'.zsqm-qp-badges { display:flex; flex-wrap:wrap; gap:4px; margin-top:6px; }',
		'.zsqm-qp-badges .zsqm-badge { border-radius:999px; font-size:10.5px; padding:1px 7px; }',
		'.zsqm-qp-close { flex:0 0 auto; width:32px; height:32px; border-radius:50%; border:1px solid var(--zsqm-border-soft) !important; background:var(--zsqm-surface) !important; color:var(--zsqm-text-muted) !important; display:inline-flex; align-items:center; justify-content:center; padding:0 !important; min-height:0 !important; cursor:pointer; font-weight:700; }',
		'.zsqm-qp-close:hover { color:var(--zsqm-text) !important; border-color:var(--zsqm-border) !important; }',
		'.zsqm-qp-idrow { display:flex; flex-wrap:wrap; gap:6px; margin-top:12px; }',
		'.zsqm-qp-idchip { display:inline-flex; align-items:center; gap:5px; padding:4px 9px; border-radius:999px; background:var(--zsqm-surface); border:1px solid var(--zsqm-border-soft); color:var(--zsqm-text-sec); font-size:11.5px; max-width:100%; }',
		'.zsqm-qp-idchip.mono { font-family:ui-monospace,SFMono-Regular,Menlo,Consolas,monospace; }',
		'.zsqm-qp-traffic { display:grid; grid-template-columns:repeat(3, 1fr); gap:8px; margin-top:12px; }',
		'.zsqm-qp-stat { padding:0 10px; min-width:0; border-left:1px solid var(--zsqm-border-soft); }',
		'.zsqm-qp-stat:first-child { padding-left:0; border-left:0; }',
		'.zsqm-qp-stat-k { font-size:10.5px; color:var(--zsqm-text-muted); margin-bottom:2px; white-space:nowrap; overflow:hidden; text-overflow:ellipsis; }',
		'.zsqm-qp-stat-v { font-size:13.5px; font-weight:700; color:var(--zsqm-text); font-variant-numeric:tabular-nums; white-space:nowrap; overflow:hidden; text-overflow:ellipsis; }',
		'.zsqm-qp-list { padding:4px 18px 6px; }',
		'.zsqm-qp-section { display:flex; align-items:center; justify-content:space-between; gap:8px; padding:11px 0 6px; font-size:12px; font-weight:700; color:var(--zsqm-text-sec); }',
		'.zsqm-qp-section-hint { font-size:10.5px; font-weight:500; color:var(--zsqm-text-muted); }',
		'.zsqm-qp-row { display:flex; align-items:center; gap:11px; padding:12px 0; border-top:1px solid var(--zsqm-border-soft); color:var(--zsqm-text); text-decoration:none; min-height:24px; }',
		'.zsqm-qp-row.is-clickable { cursor:pointer; border-radius:10px; padding-left:4px; padding-right:4px; margin-left:-4px; margin-right:-4px; }',
		'.zsqm-qp-row.is-clickable:hover { background:var(--zsqm-surface-alt); }',
		'.zsqm-qp-row.is-clickable:focus-visible { outline:2px solid var(--zsqm-accent); outline-offset:1px; }',
		'.zsqm-qp-row-switch { cursor:pointer; }',
		'.zsqm-qp-row-switch.is-disabled { cursor:not-allowed; opacity:.65; }',
		'.zsqm-qp-ico { width:26px; height:26px; flex:0 0 26px; display:inline-flex; align-items:center; justify-content:center; color:var(--zsqm-text-sec); }',
		'.zsqm-qp-row-main { flex:1 1 auto; min-width:0; display:flex; flex-direction:column; gap:2px; }',
		'.zsqm-qp-row-title { font-size:14px; font-weight:600; color:var(--zsqm-text); line-height:1.35; }',
		'.zsqm-qp-row-sub { font-size:11px; color:var(--zsqm-text-muted); line-height:1.4; overflow:hidden; text-overflow:ellipsis; white-space:nowrap; }',
		'.zsqm-qp-row-end { display:inline-flex; align-items:center; gap:4px; flex:0 0 auto; max-width:58%; justify-content:flex-end; }',
		'.zsqm-qp-val { font-size:12px; color:var(--zsqm-text-sec); font-weight:600; text-align:right; overflow:hidden; text-overflow:ellipsis; white-space:nowrap; }',
		'.zsqm-qp-val.is-empty { color:var(--zsqm-text-muted); font-weight:500; }',
		'.zsqm-qp-val.is-active { color:var(--zsqm-accent-text); }',
		'.zsqm-qp-chev { color:var(--zsqm-text-muted); opacity:.6; display:inline-flex; }',
		'.zsqm-switch { position:relative; display:inline-flex; align-items:center; flex:0 0 auto; }',
		'.zsqm-switch-input { position:absolute !important; opacity:0 !important; width:0 !important; height:0 !important; min-width:0 !important; min-height:0 !important; margin:0 !important; padding:0 !important; pointer-events:none; }',
		'.zsqm-switch-track { width:46px; height:27px; border-radius:999px; background:var(--zsqm-border); display:inline-flex; align-items:center; padding:3px; box-sizing:border-box; }',
		'.zsqm-switch-thumb { width:21px; height:21px; border-radius:50%; background:#ffffff; }',
		'.zsqm-switch-input:checked + .zsqm-switch-track { background:var(--zsqm-accent); }',
		'.zsqm-switch-input:checked + .zsqm-switch-track .zsqm-switch-thumb { transform:translateX(19px); }',
		'.zsqm-switch-input:focus-visible + .zsqm-switch-track { outline:2px solid var(--zsqm-accent); outline-offset:2px; }',
		'.zsqm-switch-danger .zsqm-switch-input:checked + .zsqm-switch-track { background:#dc2626; }',
		'.zsqm-switch-input:disabled + .zsqm-switch-track { opacity:.5; }',
		'.zsqm-qp-footer { padding:2px 18px 16px; }',
		'.zsqm-qp-other-note, .zsqm-qp-ro-note, .zsqm-qp-notice { margin:0 0 10px; padding:9px 11px; border-radius:10px; background:var(--zsqm-surface-alt); border:1px solid var(--zsqm-border-soft); font-size:11.5px; color:var(--zsqm-text-sec); line-height:1.5; }',
		'.zsqm-qp-ro-note, .zsqm-qp-notice.is-warn { background:var(--zsqm-warn-bg); color:var(--zsqm-warn-fg); border-color:var(--zsqm-warn-border); }',
		'.zsqm-qp-notice.is-ok { background:var(--zsqm-ok-bg); color:var(--zsqm-ok-fg); border-color:var(--zsqm-ok-border); }',
		'.zsqm-qp-notice.is-err { background:var(--zsqm-err-bg); color:var(--zsqm-err-fg); border-color:var(--zsqm-err-border); }',
		'.zsqm-qp-foot, #modal_overlay > .modal.zsqm-quick-modal .zsqm-qp-foot.button-row { display:flex; flex-wrap:wrap; gap:8px; align-items:center; justify-content:flex-end; margin-top:4px; }',
		'.zsqm-qp-foot-btn { display:inline-flex; align-items:center; justify-content:center; gap:5px; border-radius:11px !important; padding:8px 13px !important; min-height:36px !important; font-size:12.5px !important; font-weight:700 !important; border:1px solid var(--zsqm-border) !important; background:var(--zsqm-surface-subtle) !important; color:var(--zsqm-text) !important; cursor:pointer; }',
		'#modal_overlay > .modal.zsqm-quick-modal .zsqm-qp-foot.button-row > .zsqm-qp-foot-btn { margin:0 !important; }',
		'.zsqm-qp-foot-btn:hover { border-color:var(--zsqm-accent-border) !important; background:var(--zsqm-surface-hover) !important; color:var(--zsqm-text) !important; }',
		'.zsqm-qp-foot-btn.primary { order:2; flex:1 1 auto; background:var(--zsqm-btn-pri-bg) !important; color:#ffffff !important; border-color:transparent !important; }',
		'.zsqm-qp-foot-btn.primary:hover { filter:brightness(0.96); color:#ffffff !important; }',
		'.zsqm-qp-foot-btn.danger { background:var(--zsqm-err-bg) !important; color:var(--zsqm-err-fg) !important; border-color:var(--zsqm-err-border) !important; }',
		'.zsqm-qp-foot-btn:disabled { opacity:.55; cursor:not-allowed; }',
		'.zsqm-qp-sheet-head { display:flex; align-items:center; gap:10px; padding:16px 16px 13px; border-bottom:1px solid var(--zsqm-border-soft); background:var(--zsqm-surface-alt); }',
		'.zsqm-qp-back { flex:0 0 auto; width:34px; height:34px; border-radius:50%; border:1px solid var(--zsqm-border-soft) !important; background:var(--zsqm-surface) !important; color:var(--zsqm-text-sec) !important; display:inline-flex; align-items:center; justify-content:center; padding:0 !important; min-height:0 !important; cursor:pointer; }',
		'.zsqm-qp-sheet-title-wrap { flex:1 1 auto; min-width:0; }',
		'.zsqm-qp-sheet-title { font-size:15.5px; font-weight:800; color:var(--zsqm-text); line-height:1.3; }',
		'.zsqm-qp-sheet-sub { margin-top:2px; font-size:11.5px; color:var(--zsqm-text-muted); overflow:hidden; text-overflow:ellipsis; white-space:nowrap; }',
		'.zsqm-qp-sheet-body { padding:14px 18px 4px; display:flex; flex-direction:column; gap:11px; }',
		'.zsqm-qp-sheet .zsqm-qp-foot { padding:10px 18px 16px; }',
		'.zsqm-qp-field-label { font-size:12px; font-weight:700; color:var(--zsqm-text-sec); margin-bottom:-3px; }',
		'.zsqm-qp-presets { display:flex; flex-wrap:wrap; gap:7px; }',
		'.zsqm-qp-preset, .zsqm-qp-mini { border:1px solid var(--zsqm-border) !important; background:var(--zsqm-surface-subtle) !important; color:var(--zsqm-text-sec) !important; border-radius:999px !important; padding:5px 11px !important; min-height:29px !important; font-size:11.5px !important; font-weight:600 !important; cursor:pointer; }',
		'.zsqm-qp-preset:hover, .zsqm-qp-mini:hover { border-color:var(--zsqm-accent-border) !important; color:var(--zsqm-accent-text) !important; background:var(--zsqm-surface-hover) !important; }',
		'.zsqm-qp-preset.is-active { background:var(--zsqm-accent) !important; color:#ffffff !important; border-color:var(--zsqm-accent) !important; }',
		'.zsqm-qp-form-grid { display:grid; grid-template-columns:1fr 1fr; gap:10px; }',
		'.zsqm-qp-field { display:flex; flex-direction:column; gap:5px; font-size:11.5px; color:var(--zsqm-text-sec); min-width:0; }',
		'.zsqm-qp-input-wrap { position:relative; display:flex; align-items:center; }',
		'.zsqm-qp-input { width:100% !important; box-sizing:border-box; border-radius:10px !important; border:1px solid var(--zsqm-border) !important; background:var(--zsqm-input-bg) !important; color:var(--zsqm-text) !important; padding:7px 10px !important; min-height:36px !important; font-size:13px !important; }',
		'.zsqm-qp-input:focus { border-color:var(--zsqm-accent-border) !important; }',
		'.zsqm-qp-input-wrap .zsqm-qp-input { padding-right:54px !important; }',
		'.zsqm-qp-unit { position:absolute; right:10px; font-size:10.5px; color:var(--zsqm-text-muted); pointer-events:none; }',
		'.zsqm-qp-days { display:flex; flex-wrap:wrap; gap:6px; }',
		'.zsqm-qp-day { display:inline-flex !important; align-items:center; gap:4px; padding:5px 9px; border-radius:999px; border:1px solid var(--zsqm-border); background:var(--zsqm-surface-subtle); color:var(--zsqm-text-sec); font-size:11.5px; font-weight:600; cursor:pointer; flex-direction:row !important; }',
		'.zsqm-qp-day:has(input:checked) { background:var(--zsqm-info-bg); color:var(--zsqm-info-fg); border-color:var(--zsqm-info-border); }',
		'.zsqm-qp-day-presets { display:flex; flex-wrap:wrap; gap:6px; }',
		'.zsqm-qp-time-row { display:flex; align-items:flex-end; gap:8px; }',
		'.zsqm-qp-time-row .zsqm-qp-field { flex:1 1 0; }',
		'.zsqm-qp-time-sep { padding-bottom:9px; color:var(--zsqm-text-muted); font-size:12px; }',
		'.zsqm-qp-note { display:flex; flex-wrap:wrap; align-items:center; gap:8px; padding:9px 11px; border-radius:10px; background:var(--zsqm-warn-bg); border:1px solid var(--zsqm-warn-border); color:var(--zsqm-warn-fg); font-size:11.5px; line-height:1.5; }',
		'.zsqm-qp-note-text { flex:1 1 180px; }',
		'.zsqm-qp-note-btn { flex:0 0 auto; border:1px solid var(--zsqm-warn-border) !important; background:var(--zsqm-surface) !important; color:var(--zsqm-warn-fg) !important; border-radius:8px !important; padding:4px 9px !important; min-height:28px !important; font-size:11.5px !important; font-weight:700 !important; cursor:pointer; }',
		'.zsqm-qp-error { padding:8px 10px; border-radius:9px; background:var(--zsqm-err-bg); border:1px solid var(--zsqm-err-border); color:var(--zsqm-err-fg); font-size:11.5px; line-height:1.5; }',
		'.zsqm-qp-tip { font-size:11px; color:var(--zsqm-text-muted); line-height:1.55; padding-bottom:2px; }',
		'@media (max-width: 640px) { #modal_overlay > .modal.zsqm-modal.zsqm-quick-modal { width:calc(100% - 0.75rem); max-width:calc(100% - 0.75rem); margin:0.5rem auto; border-radius:10px; } .zsqm-qp-traffic { grid-template-columns:repeat(3, 1fr); gap:6px; } .zsqm-qp-form-grid { grid-template-columns:1fr; } .zsqm-qp-list, .zsqm-qp-footer { padding-left:14px; padding-right:14px; } .zsqm-qp-hero { padding:15px 14px 12px; } .zsqm-qp-sheet-body { padding:12px 14px 4px; } .zsqm-qp-sheet .zsqm-qp-foot { padding:9px 14px 14px; } }',
	].concat([
		'/* ---- Modern control-center components ---- */',
		'.zsqm-ov-grid { display:grid; grid-template-columns:repeat(4,minmax(0,1fr)); gap:12px; }',
		'@media (max-width: 1180px) { .zsqm-ov-grid { grid-template-columns:repeat(2,minmax(0,1fr)); } }',
		'@media (max-width: 640px) { .zsqm-ov-grid { grid-template-columns:1fr; gap:10px; } }',
		'.zsqm-ov-card { display:flex; align-items:center; justify-content:space-between; gap:10px; min-width:0; padding:12px 14px; border:1px solid var(--zsqm-border); border-radius:10px; background:var(--zsqm-surface); color:var(--zsqm-text); }',
		'.zsqm-ov-card:hover { border-color:var(--zsqm-accent-border);  }',
		'.zsqm-ov-main { min-width:0; flex:1 1 auto; }',
		'.zsqm-ov-label { font-size:11.5px; font-weight:600; color:var(--zsqm-text-muted); margin-bottom:4px; }',
		'.zsqm-ov-value { display:flex; align-items:baseline; gap:4px; font-size:22px; font-weight:800; line-height:1.2; color:var(--zsqm-text); font-variant-numeric:tabular-nums; }',
		'.zsqm-ov-unit { font-size:11.5px; font-weight:600; color:var(--zsqm-text-muted); }',
		'.zsqm-ov-foot { display:flex; flex-wrap:wrap; align-items:center; gap:4px 8px; margin-top:5px; font-size:11px; line-height:1.5; color:var(--zsqm-text-muted); }',
		'.zsqm-ov-evt-dot { display:inline-flex; align-items:center; gap:4px; white-space:nowrap; }',
		'.zsqm-ov-visual { flex:0 0 auto; display:flex; align-items:center; justify-content:center; }',
		'.zsqm-mini-ring { width:46px; height:46px; display:block; }',
		'.zsqm-ring-track { fill:none; stroke:var(--zsqm-bar-track); stroke-width:4.5; }',
		'.zsqm-ring-value { fill:none; stroke:var(--zsqm-accent); stroke-width:4.5; stroke-linecap:round; }',
		'.zsqm-mini-ring.is-ok .zsqm-ring-value { stroke:var(--zsqm-qbar-ok); }',
		'.zsqm-mini-ring.is-warn .zsqm-ring-value { stroke:var(--zsqm-warn-fg); }',
		'.zsqm-ring-text { fill:var(--zsqm-text); font-size:9.5px; font-weight:700; }',
		'.zsqm-mini-bars { width:118px; height:34px; display:block; }',
		'.zsqm-mini-track { fill:var(--zsqm-bar-track); opacity:.45; }',
		'.zsqm-evt-dot { width:8px; height:8px; border-radius:50%; display:inline-block; flex:0 0 8px; }',
		'.zsqm-donut-seg.evt-block, .zsqm-log-sev.evt-block { stroke:var(--zsqm-err-fg); background:var(--zsqm-err-fg); }',
		'.zsqm-donut-seg.evt-limit, .zsqm-log-sev.evt-limit { stroke:var(--zsqm-info-fg); background:var(--zsqm-info-fg); }',
		'.zsqm-donut-seg.evt-quota, .zsqm-log-sev.evt-quota { stroke:var(--zsqm-warn-fg); background:var(--zsqm-warn-fg); }',
		'.zsqm-donut-seg.evt-evasion, .zsqm-log-sev.evt-evasion { stroke:var(--zsqm-purple-fg); background:var(--zsqm-purple-fg); }',
		'.zsqm-donut-seg.evt-pcdn, .zsqm-log-sev.evt-pcdn { stroke:var(--zsqm-teal); background:var(--zsqm-teal); }',
		'.zsqm-donut-seg.evt-other, .zsqm-log-sev.evt-other { stroke:var(--zsqm-neutral-fg); background:var(--zsqm-neutral-fg); }',
		'.zsqm-evt-dot.evt-block { background:var(--zsqm-err-fg); }',
		'.zsqm-evt-dot.evt-limit { background:var(--zsqm-info-fg); }',
		'.zsqm-evt-dot.evt-quota { background:var(--zsqm-warn-fg); }',
		'.zsqm-evt-dot.evt-evasion { background:var(--zsqm-purple-fg); }',
		'.zsqm-evt-dot.evt-pcdn { background:var(--zsqm-teal); }',
		'.zsqm-evt-dot.evt-other { background:var(--zsqm-neutral-fg); }',
		'.zsqm-hour-seg.evt-block { fill:var(--zsqm-err-fg); }',
		'.zsqm-hour-seg.evt-limit { fill:var(--zsqm-info-fg); }',
		'.zsqm-hour-seg.evt-quota { fill:var(--zsqm-warn-fg); }',
		'.zsqm-hour-seg.evt-evasion { fill:var(--zsqm-purple-fg); }',
		'.zsqm-hour-seg.evt-pcdn { fill:var(--zsqm-teal); }',
		'.zsqm-hour-seg.evt-other { fill:var(--zsqm-neutral-fg); }',
		'.zsqm-log-charts-grid { display:grid; grid-template-columns:minmax(0,1fr) minmax(0,1.35fr); gap:0; margin-bottom:10px; padding:10px 0; border-bottom:1px solid var(--zsqm-border-soft); }',
		'@media (max-width: 920px) { .zsqm-log-charts-grid { grid-template-columns:1fr; } .zsqm-chart-card + .zsqm-chart-card { border-left:0; border-top:1px solid var(--zsqm-border-soft); padding-left:0; padding-top:12px; margin-top:12px; } }',
		'.zsqm-chart-card { min-width:0; padding:0; border:0; border-radius:0; background:transparent; }',
		'.zsqm-chart-head { display:flex; flex-wrap:wrap; align-items:baseline; justify-content:space-between; gap:4px 8px; margin-bottom:6px; font-size:12.5px; color:var(--zsqm-text); }',
		'.zsqm-chart-head .zsqm-muted { font-size:11px; }',
		'.zsqm-donut-wrap { display:flex; align-items:center; gap:16px; flex-wrap:wrap; }',
		'.zsqm-donut-svg { width:132px; height:132px; flex:0 0 132px; display:block; }',
		'.zsqm-donut-track { stroke:var(--zsqm-bar-track); opacity:.65; }',
		'.zsqm-donut-total { fill:var(--zsqm-text); font-size:22px; font-weight:800; }',
		'.zsqm-donut-sub { fill:var(--zsqm-text-muted); font-size:10.5px; font-weight:600; }',
		'.zsqm-donut-legend { display:flex; flex-direction:column; gap:6px; min-width:0; flex:1 1 150px; }',
		'.zsqm-legend-item { display:flex; align-items:center; gap:6px; min-width:0; font-size:11.5px; line-height:1.4; color:var(--zsqm-text-sec); }',
		'.zsqm-legend-label { min-width:0; overflow:hidden; text-overflow:ellipsis; white-space:nowrap; }',
		'.zsqm-legend-val { margin-left:auto; white-space:nowrap; color:var(--zsqm-text-muted); font-variant-numeric:tabular-nums; }',
		'.zsqm-hour-wrap { width:100%; overflow:hidden; }',
		'.zsqm-hour-svg { width:100%; height:auto; max-height:150px; display:block; }',
		'.zsqm-hour-grid { stroke:var(--zsqm-border-soft); stroke-width:1; stroke-dasharray:2 3; }',
		'.zsqm-chart-axis { fill:var(--zsqm-text-muted); font-size:9.5px; font-variant-numeric:tabular-nums; }',
		'.zsqm-hour-track { fill:var(--zsqm-bar-track); opacity:.4; }',
		'.zsqm-hour-seg { }',
		'.zsqm-hour-col:hover .zsqm-hour-seg { opacity:.82; }',
		'.zsqm-l7-log-card .zsqm-sec-hd { margin-bottom:10px; }',
		'.zsqm-log-toolbar { display:flex; flex-direction:column; gap:8px; padding:10px 0; border:0; border-top:1px solid var(--zsqm-border-soft); border-bottom:1px solid var(--zsqm-border-soft); border-radius:0; background:transparent; margin-bottom:10px; }',
		'.zsqm-log-search-row { display:flex; flex-wrap:wrap; align-items:center; gap:10px; }',
		'.zsqm-log-search-box { position:relative; flex:1 1 240px; min-width:0; display:flex; align-items:center; }',
		'.zsqm-log-search-ico { position:absolute; left:10px; width:15px; height:15px; color:var(--zsqm-text-muted); pointer-events:none; }',
		'.zsqm-l7-log-card .zsqm-log-search { width:100%; box-sizing:border-box; padding:5px 10px 5px 31px !important; height:34px; line-height:1.4; border-radius:8px !important; border:1px solid var(--zsqm-border) !important; background:var(--zsqm-input-bg) !important; color:var(--zsqm-text) !important; font-size:12.5px; }',
		'.zsqm-l7-log-card .zsqm-log-search:focus { border-color:var(--zsqm-accent-border) !important; }',
		'.zsqm-log-auto { display:inline-flex; align-items:center; gap:6px; font-size:12px; font-weight:600; color:var(--zsqm-text-sec); cursor:pointer; user-select:none; white-space:nowrap; }',
		'.zsqm-log-auto input { margin:0; accent-color:var(--zsqm-accent); }',
		'.zsqm-log-filter-row { display:flex; flex-wrap:wrap; align-items:center; gap:8px 14px; }',
		'.zsqm-log-filter-group { display:flex; flex-wrap:wrap; align-items:center; gap:5px; }',
		'.zsqm-log-chip { border:1px solid var(--zsqm-border) !important; background:var(--zsqm-surface) !important; color:var(--zsqm-text-sec) !important; padding:3px 10px !important; min-height:27px !important; border-radius:999px !important; font-size:11.5px !important; font-weight:600 !important; cursor:pointer; line-height:1.35 !important; }',
		'.zsqm-log-chip:hover { border-color:var(--zsqm-accent-border) !important; color:var(--zsqm-accent-text) !important; background:var(--zsqm-surface-hover) !important; }',
		'.zsqm-log-chip.is-active { background:var(--zsqm-accent) !important; border-color:var(--zsqm-accent) !important; color:#ffffff !important; }',
		'.zsqm-log-summary { margin:0 2px 8px; font-size:11.5px; color:var(--zsqm-text-muted); }',
		'.zsqm-log-groups { display:flex; flex-direction:column; gap:8px; }',
		'.zsqm-log-group { border:0; border-bottom:1px solid var(--zsqm-border-soft); border-radius:0; background:transparent; color:var(--zsqm-text); }',
		'.zsqm-log-group:hover { border-color:var(--zsqm-border-soft); }',
		'.zsqm-log-group.is-single { padding:10px 0; }',
		'.zsqm-log-group > summary { list-style:none; cursor:pointer; }',
		'.zsqm-log-group > summary::-webkit-details-marker { display:none; }',
		'.zsqm-log-group-summary { display:flex; flex-wrap:wrap; align-items:center; gap:6px 8px; padding:10px 0; min-width:0; }',
		'.zsqm-log-group.is-single .zsqm-log-group-summary { padding:0; cursor:default; }',
		'.zsqm-log-sev { width:8px; height:8px; border-radius:50%; flex:0 0 8px; display:inline-block; }',
		'.zsqm-log-event-tag { display:inline-flex; align-items:center; padding:2px 7px; border-radius:5px; border:1px solid transparent; font-size:11.5px; font-weight:700; white-space:nowrap; }',
		'.zsqm-log-count { padding:0; border:0; border-radius:0; background:transparent; color:var(--zsqm-text-muted); font-size:11px; font-weight:700; white-space:nowrap; }',
		'.zsqm-log-dev { display:inline-flex; align-items:baseline; gap:3px; min-width:0; font-size:12.5px; color:var(--zsqm-text); }',
		'.zsqm-log-mac { font-family:ui-monospace,SFMono-Regular,Menlo,Consolas,monospace; font-size:11px; font-weight:400; color:var(--zsqm-text-muted); white-space:nowrap; }',
		'.zsqm-log-app { font-size:12px; color:var(--zsqm-text-sec); }',
		'.zsqm-log-detail { font-size:12px; color:var(--zsqm-text-muted); }',
		'.zsqm-log-time { margin-left:auto; font-size:11.5px; color:var(--zsqm-text-muted); white-space:nowrap; font-variant-numeric:tabular-nums; }',
		'.zsqm-log-chevron { color:var(--zsqm-text-muted); font-size:11px; }',
		'.zsqm-log-group[open] .zsqm-log-chevron { transform:rotate(180deg); }',
		'.zsqm-log-event-list { border-top:1px solid var(--zsqm-border-soft); padding:8px 0 10px 20px; display:flex; flex-direction:column; gap:4px; }',
		'.zsqm-log-event-row { display:flex; flex-wrap:wrap; gap:2px 12px; font-size:11.5px; line-height:1.55; }',
		'.zsqm-log-event-time { min-width:72px; color:var(--zsqm-text-muted); font-variant-numeric:tabular-nums; }',
		'.zsqm-log-event-detail { color:var(--zsqm-text-sec); }',
		'.zsqm-log-empty { padding:24px 0 16px; text-align:left; border:0; border-top:1px solid var(--zsqm-border-soft); border-radius:0; background:transparent; }',
		'.zsqm-log-empty-title { font-size:13px; font-weight:700; color:var(--zsqm-text); margin-bottom:4px; }',
		'.zsqm-log-empty .zsqm-btn-row, .zsqm-log-empty > .cbi-button { margin-top:10px; }',
		'.zsqm-l7-card .zsqm-sec-hd { margin-bottom:10px; }',
		'.zsqm-l7-layout { display:grid; grid-template-columns:minmax(160px,190px) minmax(0,1fr); gap:12px; align-items:stretch; }',
		'@media (max-width: 820px) { .zsqm-l7-layout { grid-template-columns:1fr; } }',
		'.zsqm-l7-gauge-box { display:flex; flex-direction:column; align-items:center; justify-content:center; text-align:center; gap:4px; padding:4px 16px 4px 0; border:0; border-right:1px solid var(--zsqm-border-soft); border-radius:0; background:transparent; }',
		'.zsqm-gauge-svg { width:146px; height:146px; max-width:100%; display:block; }',
		'.zsqm-gauge-track { fill:none; stroke:var(--zsqm-bar-track); stroke-width:12; opacity:.7; }',
		'.zsqm-gauge-value { fill:none; stroke:var(--zsqm-accent); stroke-width:12; stroke-linecap:round; }',
		'.zsqm-gauge-svg.is-warn .zsqm-gauge-value { stroke:var(--zsqm-warn-fg); }',
		'.zsqm-gauge-num { fill:var(--zsqm-text); font-size:24px; font-weight:800; }',
		'.zsqm-gauge-sub { fill:var(--zsqm-text-muted); font-size:9px; font-weight:600; }',
		'.zsqm-l7-gauge-meta { display:flex; flex-direction:column; gap:2px; }',
		'.zsqm-l7-gauge-title { font-size:12.5px; font-weight:700; color:var(--zsqm-text); }',
		'.zsqm-l7-gauge-desc { font-size:11px; color:var(--zsqm-text-muted); line-height:1.5; }',
		'.zsqm-l7-ranks { display:flex; flex-direction:column; gap:0; min-width:0; }',
		'.zsqm-l7-row { display:grid; grid-template-columns:minmax(150px,1.12fr) minmax(170px,1.25fr) auto; gap:10px; align-items:center; padding:9px 0; border:0; border-top:1px solid var(--zsqm-border-soft); border-radius:0; background:transparent; color:var(--zsqm-text); }',
		'@media (max-width: 760px) { .zsqm-l7-row { grid-template-columns:1fr; gap:7px; } .zsqm-l7-row-actions { justify-content:flex-start; } }',
		'.zsqm-l7-row.is-active { border-color:var(--zsqm-border-soft); background:transparent; }',
		'.zsqm-l7-row-main { min-width:0; }',
		'.zsqm-l7-row-top { display:flex; flex-wrap:wrap; align-items:center; gap:6px; min-width:0; }',
		'.zsqm-l7-dot { width:7px; height:7px; border-radius:50%; background:var(--zsqm-border); flex:0 0 7px; display:inline-block; }',
		'.zsqm-l7-dot.is-on { background:var(--zsqm-text-sec); }',
		'.zsqm-l7-name { font-size:12.5px; font-weight:700; min-width:0; overflow:hidden; text-overflow:ellipsis; white-space:nowrap; max-width:100%; }',
		'.zsqm-l7-flows { font-size:10.5px; font-weight:600; padding:0; border-radius:0; background:transparent; color:var(--zsqm-text-muted); border:0; white-space:nowrap; }',
		'.zsqm-l7-flows.is-on { background:transparent; color:var(--zsqm-text); border-color:transparent; }',
		'.zsqm-l7-scope { margin-top:2px; font-size:10.5px; color:var(--zsqm-text-muted); white-space:nowrap; overflow:hidden; text-overflow:ellipsis; }',
		'.zsqm-l7-bars { display:flex; flex-direction:column; gap:4px; min-width:0; }',
		'.zsqm-l7-bar-line { display:flex; align-items:center; gap:6px; min-width:0; }',
		'.zsqm-l7-bar-k { flex:0 0 12px; font-size:11px; font-weight:700; text-align:center; }',
		'.zsqm-l7-bar-k.is-up { color:var(--zsqm-warn-fg); }',
		'.zsqm-l7-bar-k.is-down { color:var(--zsqm-teal); }',
		'.zsqm-l7-bar-track { flex:1 1 auto; height:6px; border-radius:999px; background:var(--zsqm-bar-track); overflow:hidden; min-width:40px; }',
		'.zsqm-l7-bar-fill { height:100%; border-radius:999px; transform-origin:left center; }',
		'.zsqm-l7-bar-fill.is-up { background:var(--zsqm-warn-fg); }',
		'.zsqm-l7-bar-fill.is-down { background:var(--zsqm-teal); }',
		'.zsqm-l7-bar-v { flex:0 0 62px; text-align:right; font-size:10.5px; color:var(--zsqm-text-muted); font-variant-numeric:tabular-nums; white-space:nowrap; }',
		'.zsqm-l7-row-actions { display:flex; flex-wrap:wrap; gap:4px; justify-content:flex-end; align-items:center; }',
		'.zsqm-l7-empty { display:flex; align-items:center; gap:12px; border:0; border-top:1px solid var(--zsqm-border-soft); border-radius:0; padding:14px 0 4px; background:transparent; min-height:0; }',
		'.zsqm-l7-empty-art { flex:0 0 96px; }',
		'.zsqm-bucket-illustration { width:96px; height:64px; display:block; }',
		'.zsqm-l7-empty-main { min-width:0; flex:1 1 auto; }',
		'.zsqm-l7-empty-title { font-size:13px; font-weight:700; color:var(--zsqm-text); margin-bottom:3px; }',
		'.zsqm-l7-empty .zsqm-btn-row { margin-top:8px; }',
		'@media (max-width: 560px) { .zsqm-l7-empty { flex-direction:column; align-items:flex-start; } }',
		'.zsqm-policy-empty { display:flex; align-items:center; gap:18px; padding:14px 0 2px; border:0; border-top:1px solid var(--zsqm-border-soft); border-radius:0; background:transparent; }',
		'@media (max-width: 760px) { .zsqm-policy-empty { flex-direction:column; align-items:flex-start; } }',
		'.zsqm-policy-empty-art { flex:0 0 138px; }',
		'.zsqm-policy-illustration { width:138px; height:100px; display:block; }',
		'.zsqm-policy-empty-main { min-width:0; flex:1 1 auto; }',
		'.zsqm-policy-empty-title { font-size:15px; font-weight:800; color:var(--zsqm-text); margin-bottom:4px; }',
		'.zsqm-policy-empty-desc { font-size:12.5px; color:var(--zsqm-text-muted); line-height:1.6; }',
		'.zsqm-policy-steps { display:grid; grid-template-columns:repeat(3,minmax(0,1fr)); gap:16px; margin:11px 0; }',
		'@media (max-width: 760px) { .zsqm-policy-steps { grid-template-columns:1fr; } }',
		'.zsqm-policy-step { display:flex; align-items:flex-start; gap:8px; padding:0; border:0; border-radius:0; background:transparent; }',
		'.zsqm-policy-step-n { flex:0 0 auto; width:auto; height:auto; border-radius:0; display:inline-flex; align-items:flex-start; justify-content:center; background:transparent; border:0; color:var(--zsqm-text-muted); font-size:11.5px; font-weight:700; line-height:1.55; }',
		'.zsqm-policy-step-t { font-size:12px; font-weight:700; color:var(--zsqm-text); line-height:1.4; }',
		'.zsqm-policy-step-d { font-size:11px; color:var(--zsqm-text-muted); line-height:1.5; margin-top:1px; }',
		'.zsqm-ill-ground { fill:var(--zsqm-surface-subtle); }',
		'.zsqm-ill-box { fill:var(--zsqm-surface); stroke:var(--zsqm-border); stroke-width:1.6; }',
		'.zsqm-ill-dot { fill:var(--zsqm-accent); }',
		'.zsqm-ill-dot.is-soft { fill:var(--zsqm-teal); }',
		'.zsqm-ill-line { fill:var(--zsqm-bar-track); }',
		'.zsqm-ill-stroke { fill:none; stroke:var(--zsqm-border); stroke-width:2; stroke-linecap:round; }',
		'.zsqm-ill-shield { fill:var(--zsqm-info-bg); stroke:var(--zsqm-accent); stroke-width:2; }',
		'.zsqm-ill-check { fill:none; stroke:var(--zsqm-ok-fg); stroke-width:3; stroke-linecap:round; stroke-linejoin:round; }',
		'.zsqm-ill-orb { fill:var(--zsqm-warn-bg); stroke:var(--zsqm-warn-border); stroke-width:1.5; }',
		'.zsqm-ill-spark { fill:none; stroke:var(--zsqm-accent-border); stroke-width:2; stroke-linecap:round; opacity:.6; }',
		'.zsqm-unmanaged-box { padding:10px 0 12px; border:0; border-top:1px solid var(--zsqm-border-soft); border-radius:0; background:transparent; margin-bottom:2px; }',
		'.zsqm-unmanaged-head { display:flex; flex-wrap:wrap; align-items:center; justify-content:space-between; gap:6px; }',
		'.zsqm-unmanaged-title { font-size:12.5px; font-weight:700; color:var(--zsqm-text); }',
		'.zsqm-unmanaged-count { display:inline-flex; align-items:center; justify-content:center; min-width:20px; height:20px; padding:0 6px; margin-left:5px; border-radius:999px; background:var(--zsqm-warn-bg); border:1px solid var(--zsqm-warn-border); color:var(--zsqm-warn-fg); font-size:11px; font-weight:800; }',
		'.zsqm-unmanaged-grid { display:grid; grid-template-columns:repeat(auto-fill,minmax(min(250px,100%),1fr)); gap:0 18px; margin-top:4px; }',
		'.zsqm-unmanaged-card { display:flex; align-items:center; gap:9px; flex:1 1 auto; width:100%; min-width:0; text-align:left; padding:8px 0; border:0 !important; border-bottom:1px solid var(--zsqm-border-soft) !important; border-radius:0 !important; background:transparent !important; color:var(--zsqm-text) !important; cursor:pointer; box-shadow:none !important; }',
		'.zsqm-unmanaged-card:hover { background:transparent !important; border-color:var(--zsqm-border) !important; box-shadow:none !important; transform:none !important; }',
		'.zsqm-unmanaged-avatar { flex:0 0 24px; width:24px; height:24px; border-radius:0; display:inline-flex; align-items:center; justify-content:center; background:transparent; border:0; color:var(--zsqm-text-muted); }',
		'.zsqm-udev-svg { width:18px; height:18px; display:block; }',
		'.zsqm-unmanaged-info { min-width:0; flex:1 1 auto; }',
		'.zsqm-unmanaged-name { font-size:12.5px; font-weight:700; color:var(--zsqm-text); white-space:nowrap; overflow:hidden; text-overflow:ellipsis; }',
		'.zsqm-unmanaged-meta { font-size:10.5px; color:var(--zsqm-text-muted); white-space:normal; overflow-wrap:anywhere; line-height:1.35; font-family:ui-monospace,SFMono-Regular,Menlo,Consolas,monospace; margin-top:1px; }',
		'.zsqm-unmanaged-tags { display:flex; flex-wrap:wrap; gap:4px; margin-top:4px; }',
		'.zsqm-unmanaged-tag { font-size:10px; font-weight:600; padding:1px 6px; border-radius:4px; background:var(--zsqm-surface-subtle); border:1px solid var(--zsqm-border-soft); color:var(--zsqm-text-muted); white-space:nowrap; }',
		'.zsqm-unmanaged-tag.is-app { background:var(--zsqm-info-bg); border-color:var(--zsqm-info-border); color:var(--zsqm-info-fg); max-width:150px; overflow:hidden; text-overflow:ellipsis; }',
		'.zsqm-unmanaged-cta { flex:0 0 auto; font-size:11px; font-weight:700; color:var(--zsqm-accent-text); white-space:nowrap; }',
		'.zsqm-unmanaged-more { flex:1 1 100%; font-size:11px; color:var(--zsqm-text-muted); }',
		'.zsqm-policy-metrics { display:flex; flex-wrap:wrap; gap:5px; }',
		'.zsqm-policy-pill { display:inline-flex; align-items:center; padding:0; border:0; border-radius:0; background:transparent; color:var(--zsqm-text-muted); font-size:11px; font-weight:600; white-space:nowrap; }',
		'.zsqm-policy-pill.is-on { background:transparent; border-color:transparent; color:var(--zsqm-text-sec); }',
		'.zsqm-policy-pill.is-limit { background:transparent; border-color:transparent; color:var(--zsqm-text-muted); }',
		'.zsqm-quota-bars { margin-top:6px; padding:7px 0 0; border:0; border-top:1px solid var(--zsqm-border-soft); border-radius:0; background:transparent; }',
		'.zsqm-quota-bars.is-hit { border-top-color:var(--zsqm-err-border); background:transparent; }',
		'.zsqm-quota-head { display:flex; justify-content:space-between; align-items:baseline; gap:6px; font-size:11px; font-weight:700; color:var(--zsqm-text-sec); margin-bottom:4px; }',
		'.zsqm-quota-row + .zsqm-quota-row { margin-top:5px; }',
		'.zsqm-quota-meta { display:flex; align-items:baseline; gap:6px; font-size:11px; color:var(--zsqm-text-muted); }',
		'.zsqm-quota-k { font-weight:600; color:var(--zsqm-text-sec); white-space:nowrap; }',
		'.zsqm-quota-v { flex:1 1 auto; text-align:right; font-variant-numeric:tabular-nums; }',
		'.zsqm-quota-pct { min-width:34px; text-align:right; color:var(--zsqm-text); font-variant-numeric:tabular-nums; }',
		'.zsqm-quota-row .zsqm-qbar { margin-top:3px; }',
		'.zsqm-quota-row.is-duration .zsqm-qbar-fill { background:var(--zsqm-accent); }',
		'.zsqm-quota-row.is-traffic .zsqm-qbar-fill { background:var(--zsqm-teal); }',
		'.zsqm-quota-bars.is-hit .zsqm-qbar-fill { background:var(--zsqm-err-fg); }',
		'.zsqm-wrap .cbi-button:disabled, .zsqm-modal .cbi-button:disabled { opacity:.55 !important; cursor:not-allowed !important; }',
		'@media (prefers-reduced-motion: reduce) { .zsqm-schedule-panel *, .zsqm-l7-log-card *, .zsqm-ov-grid * { } }',
		'.zsqm-icon { display:inline-block; vertical-align:middle; flex:0 0 auto; }',
		'.zsqm-alertbar-item { display:flex; align-items:flex-start; gap:6px; }',
		'.zsqm-alertbar-ico { flex:0 0 15px; margin-top:2px; }',
		'.zsqm-feedback-glyph { display:inline-flex; align-items:center; justify-content:center; }',
		'.zsqm-feedback-glyph .zsqm-icon, .zsqm-feedback-close .zsqm-icon, .zsqm-log-chevron .zsqm-icon, .zsqm-log-search-ico { display:block; }',
		'.zsqm-feedback-close { display:inline-flex; align-items:center; justify-content:center; width:22px; height:22px; }',
		'.zsqm-log-chevron { color:var(--zsqm-text-muted); display:inline-flex; align-items:center; justify-content:center; }',
		'.zsqm-log-group[open] .zsqm-log-chevron { transform:rotate(180deg); }',
		'.zsqm-chart-card + .zsqm-chart-card { border-left:1px solid var(--zsqm-border-soft); padding-left:18px; }',
		'.zsqm-l7-row:first-child { border-top:0; }',
		'.zsqm-udev-svg { width:18px; height:18px; display:block; }',
		'@media (max-width: 820px) { .zsqm-l7-gauge-box { border-right:0; border-bottom:1px solid var(--zsqm-border-soft); padding:0 0 12px; } }',
		'.zsqm-wrap input:focus, .zsqm-wrap select:focus, .zsqm-wrap textarea:focus, .zsqm-modal input:focus, .zsqm-modal select:focus, .zsqm-modal textarea:focus { outline:2px solid var(--zsqm-accent); outline-offset:1px; }',
		'.zsqm-flows-panel { padding:16px; }',
		'.zsqm-flows-head { display:flex; flex-wrap:wrap; align-items:flex-start; justify-content:space-between; gap:10px; margin-bottom:10px; }',
		'.zsqm-flows-head-main { min-width:0; flex:1 1 280px; }',
		'.zsqm-flow-toolbar { display:flex; flex-wrap:wrap; align-items:center; justify-content:space-between; gap:8px 16px; padding:10px 0; border-top:1px solid var(--zsqm-border-soft); border-bottom:1px solid var(--zsqm-border-soft); }',
		'.zsqm-flow-search-wrap { position:relative; display:flex; align-items:center; flex:1 1 240px; max-width:360px; min-width:0; }',
		'.zsqm-flow-search-ico { position:absolute; left:9px; width:15px; height:15px; color:var(--zsqm-text-muted); pointer-events:none; }',
		'.zsqm-flows-panel .zsqm-flow-search-input { width:100%; box-sizing:border-box; padding:5px 10px 5px 30px !important; height:32px; line-height:1.4; border:1px solid var(--zsqm-border) !important; border-radius:6px !important; background:var(--zsqm-input-bg) !important; color:var(--zsqm-text) !important; font-size:12.5px; }',
		'.zsqm-flow-quick { display:flex; align-items:center; gap:14px; flex-wrap:wrap; }',
		'.zsqm-flows-panel .zsqm-flow-quick-btn { border:0 !important; border-bottom:2px solid transparent !important; border-radius:0 !important; background:transparent !important; color:var(--zsqm-text-muted) !important; padding:3px 0 !important; min-height:0 !important; font-size:12px !important; font-weight:600 !important; line-height:1.4 !important; cursor:pointer; box-shadow:none !important; }',
		'.zsqm-flows-panel .zsqm-flow-quick-btn:hover { color:var(--zsqm-text) !important; }',
		'.zsqm-flows-panel .zsqm-flow-quick-btn.is-active { color:var(--zsqm-text) !important; border-bottom-color:var(--zsqm-text) !important; }',
		'.zsqm-flows-body { min-width:0; }',
		'.zsqm-flow-stats { display:grid; grid-template-columns:repeat(4,minmax(0,1fr)); border-bottom:1px solid var(--zsqm-border-soft); }',
		'.zsqm-flow-stat { padding:12px 14px; min-width:0; border-left:1px solid var(--zsqm-border-soft); }',
		'.zsqm-flow-stat:first-child { border-left:0; padding-left:0; }',
		'.zsqm-flow-stat-label { font-size:11.5px; font-weight:600; color:var(--zsqm-text-muted); margin-bottom:4px; }',
		'.zsqm-flow-stat-value { display:flex; align-items:baseline; gap:4px; font-size:20px; font-weight:800; line-height:1.2; color:var(--zsqm-text); font-variant-numeric:tabular-nums; }',
		'.zsqm-flow-stat-unit { font-size:11.5px; font-weight:600; color:var(--zsqm-text-muted); }',
		'.zsqm-flow-stat-bar { height:3px; margin-top:6px; border-radius:2px; background:var(--zsqm-bar-track); overflow:hidden; }',
		'.zsqm-flow-stat-bar-fill { height:100%; background:var(--zsqm-text-sec); border-radius:2px; }',
		'.zsqm-flow-stat-foot { margin-top:5px; font-size:11px; color:var(--zsqm-text-muted); line-height:1.45; }',
		'.zsqm-flow-insights { display:grid; grid-template-columns:minmax(0,1.1fr) minmax(0,1fr); border-bottom:1px solid var(--zsqm-border-soft); }',
		'.zsqm-flow-insight { padding:12px 14px; min-width:0; }',
		'.zsqm-flow-insight:first-child { padding-left:0; }',
		'.zsqm-flow-insight + .zsqm-flow-insight { border-left:1px solid var(--zsqm-border-soft); }',
		'.zsqm-flow-insight-head { display:flex; flex-wrap:wrap; align-items:baseline; justify-content:space-between; gap:4px 8px; margin-bottom:8px; font-size:12.5px; color:var(--zsqm-text); }',
		'.zsqm-flow-insight-head .zsqm-muted { font-size:11px; }',
		'.zsqm-flow-dist { display:flex; height:12px; border-radius:3px; overflow:hidden; background:var(--zsqm-bar-track); margin-bottom:8px; }',
		'.zsqm-flow-dist-seg { display:block; height:100%; min-width:2px; }',
		'.zsqm-flow-dist-legend { display:grid; grid-template-columns:repeat(auto-fill,minmax(min(185px,100%),1fr)); gap:4px 12px; }',
		'.zsqm-flow-dist-legend-item { display:flex; align-items:center; gap:6px; min-width:0; font-size:11.5px; color:var(--zsqm-text-muted); }',
		'.zsqm-flow-qdot { width:7px; height:7px; border-radius:50%; flex:0 0 7px; display:inline-block; }',
		'.zsqm-flow-dist-name { color:var(--zsqm-text-sec); white-space:nowrap; }',
		'.zsqm-flow-dist-val { margin-left:auto; white-space:nowrap; font-variant-numeric:tabular-nums; }',
		'.zsqm-flow-top { display:flex; flex-direction:column; gap:6px; }',
		'.zsqm-flow-top-row { display:grid; grid-template-columns:minmax(0,1.5fr) minmax(60px,1fr) 62px; align-items:center; gap:8px; font-size:11.5px; }',
		'.zsqm-flow-top-label { overflow:hidden; text-overflow:ellipsis; white-space:nowrap; color:var(--zsqm-text-sec); }',
		'.zsqm-flow-top-track { height:5px; border-radius:2px; background:var(--zsqm-bar-track); overflow:hidden; }',
		'.zsqm-flow-top-fill { height:100%; background:var(--zsqm-accent); border-radius:2px; }',
		'.zsqm-flow-top-val { text-align:right; color:var(--zsqm-text); font-variant-numeric:tabular-nums; white-space:nowrap; }',
		'.zsqm-flows-scroll { max-height:560px; overflow-y:auto; border-bottom:1px solid var(--zsqm-border-soft); }',
		'.zsqm-flows-table { table-layout:fixed; width:100%; min-width:760px; }',
		'.zsqm-flows-table th { padding:8px; font-size:11.5px; vertical-align:bottom; white-space:nowrap; }',
		'.zsqm-flows-table td { padding:9px 8px; vertical-align:top; font-size:12px; }',
		'.zsqm-flows-table th:first-child, .zsqm-flows-table td:first-child { padding-left:0; }',
		'.zsqm-flows-table th:last-child, .zsqm-flows-table td:last-child { padding-right:0; text-align:right; }',
		'.zsqm-flow-row:hover td { background:var(--zsqm-surface-alt); }',
		'.zsqm-flow-proto { font-family:ui-monospace,SFMono-Regular,Menlo,Consolas,monospace; font-size:11px; font-weight:700; color:var(--zsqm-text-sec); letter-spacing:.2px; }',
		'.zsqm-flow-endpoint-cell { min-width:0; }',
		'.zsqm-flow-ep { line-height:1.45; white-space:normal; overflow-wrap:anywhere; color:var(--zsqm-text); }',
		'.zsqm-flow-origin { margin-top:2px; font-size:11px; color:var(--zsqm-text-muted); }',
		'.zsqm-flow-q { display:inline-flex; align-items:center; gap:6px; color:var(--zsqm-text-sec); white-space:nowrap; }',
		'.zsqm-flow-hw { font-family:ui-monospace,SFMono-Regular,Menlo,Consolas,monospace; font-size:11px; font-weight:600; color:var(--zsqm-text-muted); white-space:nowrap; }',
		'.zsqm-flow-hw.is-hw { color:var(--zsqm-text-sec); }',
		'.zsqm-flow-rate { color:var(--zsqm-text-muted); font-variant-numeric:tabular-nums; white-space:nowrap; }',
		'.zsqm-flow-rate.is-active { color:var(--zsqm-text); font-weight:600; }',
		'.zsqm-flow-cap { margin-top:2px; font-size:11px; color:var(--zsqm-text-muted); }',
		'.zsqm-flow-bytes-head { display:flex; align-items:baseline; justify-content:space-between; gap:6px; font-variant-numeric:tabular-nums; white-space:nowrap; }',
		'.zsqm-flow-bytes-head strong { color:var(--zsqm-text); font-weight:600; }',
		'.zsqm-flow-pps { font-size:11px; color:var(--zsqm-text-muted); }',
		'.zsqm-flow-bytes-track { height:3px; margin-top:4px; border-radius:2px; background:var(--zsqm-bar-track); overflow:hidden; }',
		'.zsqm-flow-bytes-fill { height:100%; background:var(--zsqm-accent); border-radius:2px; }',
		'.zsqm-flow-actions { white-space:nowrap; }',
		'.zsqm-flow-empty { padding:28px 0 18px; }',
		'.zsqm-flow-empty-title { font-size:13px; font-weight:700; color:var(--zsqm-text); margin-bottom:4px; }',
		'.zsqm-flow-empty .cbi-button { margin-top:10px; }',
		'.zsqm-flow-limit-note { padding:8px 0; font-size:11px; color:var(--zsqm-text-muted); }',
		'@media (max-width: 760px) { .zsqm-flow-stats { grid-template-columns:repeat(2,minmax(0,1fr)); } .zsqm-flow-stat { padding:10px 10px; } .zsqm-flow-stat:nth-child(3) { border-left:0; padding-left:0; } .zsqm-flow-stat:nth-child(3), .zsqm-flow-stat:nth-child(4) { border-top:1px solid var(--zsqm-border-soft); } .zsqm-flow-insights { grid-template-columns:1fr; } .zsqm-flow-insight { padding:12px 0; } .zsqm-flow-insight + .zsqm-flow-insight { border-left:0; border-top:1px solid var(--zsqm-border-soft); } .zsqm-flows-panel .zsqm-sec-hd { align-items:flex-start; } }',
	]).join('\n');
})();

return view.extend(Object.assign({}, sqmWizard.methods, sqmAudit.methods, sqmDrill.methods, sqmDevice.methods, sqmModern.methods, {
	activePanel: 'overview',
	l7LogQuery: '',
	l7LogEvent: 'all',
	l7LogRange: 'all',
	l7LogOpen: {},
	_l7LabelFn: null,
	selectedMac: 'ALL',
	pieDimension: 'app',
	histRangeMode: 'today',
	histStart: '',
	histEnd: '',
	connFilter: '',
	connQuickFilter: 'all',
	/* Flow table sort: key is one of proto/queue/rate/bytes/pps, dir is 1 or -1 */
	connSortKey: 'bytes',
	connSortDir: -1,
	pollPaused: false,
	weightDraft: null,
	guideDismissed: false,
	lastStatus: null,
	lastMacSnap: null,
	lastConns: null,
	lastHistory: null,
	lastAlerts: null,
	mapWrap: null,
	devListScrollTop: 0,
	devListHovered: false,
	devListHoldUntil: 0,
	clientOrderKeys: null,
	devQuery: '',
	devFilter: 'all',
	panelReqSeq: 0,
	netAliasMap: {},
	/* Last action / poll feedback shown below the page header. */
	lastFeedback: null,
	busyCount: 0,
	lastRefreshTs: 0,
	pollError: '',
	/* Drill snapshots: persisted browser-side, never sent to the device. */
	drillSnaps: null,
	drillSelected: null,
	drillSelectionInit: false,
	drillForm: null,
	drillImportError: '',

	execJson: function(args, fallback) {
		return fs.exec_direct('/usr/sbin/sqm-npu-ctl', args, 'json').then(function(res) {
			return (res && typeof res === 'object') ? res : (fallback || {});
		}).catch(function() {
			return fallback || {};
		});
	},

	/*
	 * Like execJson() but a failed or empty status read is surfaced to
	 * the caller so the UI can flag stale data (execJson() silently
	 * substitutes its fallback, which hides a dead rpcd daemon).
	 */
	execJsonStrict: function(args) {
		return fs.exec_direct('/usr/sbin/sqm-npu-ctl', args, 'json').then(function(res) {
			if (!res || typeof res !== 'object' || Array.isArray(res))
				throw new Error(_('Failed to read status: the service returned no valid data'));
			return res;
		});
	},

	withSession: function(args) {
		var out = Array.isArray(args) ? args.slice() : [];
		if (typeof L !== 'undefined' && L.env && L.env.sessionid)
			out.push('--session=' + String(L.env.sessionid));
		return out;
	},

	isReadOnly: function() {
		try {
			return (typeof L !== 'undefined' && typeof L.hasViewPermission === 'function' &&
				L.hasViewPermission() === false);
		} catch (e) {
			return false;
		}
	},

	commitSqmUci: function() {
		return uci.save().then(function() {
			return uci.changes();
		}).then(function(changes) {
			if (!changes || !changes['sqm-npu'] || !changes['sqm-npu'].length)
				return;
			return callUciCommit('sqm-npu').then(function() {
				return ui.changes && typeof ui.changes.init === 'function'
					? ui.changes.init() : null;
			});
		});
	},

	syncFormMapField: function(optName, val, isFlag, skipUci) {
		if (!skipUci)
			uci.set('sqm-npu', 'wan', optName, String(val));
		if (typeof document === 'undefined') return;
		var cbid = 'cbid.sqm-npu.wan.' + optName;
		var wid = 'widget.' + cbid;
		var el = document.getElementById(wid) ||
		         document.querySelector('[name="' + cbid + '"]') ||
		         document.querySelector('[data-field="' + cbid + '"] input');
		if (!el) return;
		if (isFlag || el.type === 'checkbox') {
			el.checked = (String(val) === '1' || val === true);
		} else {
			el.value = String(val);
		}
	},

	buildNetAliasMap: function(nets) {
		var map = {};
		(Array.isArray(nets) ? nets : []).forEach(function(net) {
			if (!net || typeof net.getName !== 'function')
				return;
			var name = String(net.getName() || '').trim();
			if (!name) return;
			var dev = (typeof net.getL3Device === 'function' && net.getL3Device()) ||
			          (typeof net.getDevice === 'function' && net.getDevice());
			var devName = dev && typeof dev.getName === 'function' ? String(dev.getName() || '').trim() : '';
			if (devName && devName.charAt(0) !== '@')
				map['@' + name] = devName;
		});
		return map;
	},

	resolveWanAlias: function(val) {
		var s = String(val || '').trim();
		if (!s) return '';
		if (s.charAt(0) === '@')
			return (this.netAliasMap && this.netAliasMap[s]) || '';
		return s;
	},

	customTextLoaded: false,
	customTextLoading: false,
	overviewPollTick: 0,

	ensureCustomOafLoaded: function() {
		var self = this;
		if (this.customTextLoaded || this.customTextLoading)
			return Promise.resolve();
		this.customTextLoading = true;
		return L.resolveDefault(fs.read_direct(CUSTOM_OAF_PATH), '').then(function(txt) {
			self.customTextLoading = false;
			self.customTextLoaded = true;
			if (!self.customTextRef)
				self.customTextRef = { value: txt || '', dirty: false };
			else if (!self.customTextRef.dirty)
				self.customTextRef.value = txt || '';
			if (self.activePanel === 'rules')
				self.refreshActiveView(true);
		});
	},

	load: function() {
		var self = this;
		return Promise.all([
			uci.load('sqm-npu'),
			self.execJson(['status'], {}),
			self.execJson(['mac-snap'], { available: false, clients: [], rules: [] }),
			self.execJson(['history'], { available: false, entries: [] }),
			self.execJson(['alerts'], { available: false, entries: [] })
		]);
	},

	resolveShaperRates: function(st) {
		var cfg = (st && st.config) || {};
		var active = !!(st && (st.experimental_sqm === 'Y' || Number(cfg.enabled) > 0));
		if (!active)
			return { ul: 0, dl: 0, active: false };
		var ar = (st && st.autorate) || {};
		if (ar.running && (Number(ar.ul_kbps) > 0 || Number(ar.dl_kbps) > 0))
			return { ul: Number(ar.ul_kbps) || 0, dl: Number(ar.dl_kbps) || 0, active: true };
		var shapers = (st && Array.isArray(st.shapers)) ? st.shapers : [];
		var portShapers = shapers.filter(function(sh) {
			return sh && (sh.queue === 'port' || Number(sh.queue) === 8) && String(sh.iface || '').trim();
		});
		var hasPon = portShapers.some(function(sh) { return String(sh.iface || '').trim() === 'pon'; });
		var wanPhys = String(cfg.wan_phys || '').trim();
		var rawWan = String(cfg.wan_dev || '').trim();
		if (!wanPhys && rawWan && rawWan !== 'auto' &&
		    rawWan.indexOf('pppoe-') !== 0 && rawWan.charAt(0) !== '@')
			wanPhys = rawWan.split('.')[0];
		if (!wanPhys && hasPon)
			wanPhys = 'pon';
		var wanDlPipeRate = 0;
		shapers.forEach(function(sh) {
			if (sh && (sh.queue === 'wan_dl_pipe' || Number(sh.queue) === 9))
				wanDlPipeRate = Number(sh.rate_kbps) || 0;
		});
		var ul = 0, dl = 0, eth0Fallback = 0;
		portShapers.forEach(function(sh) {
			var ifn = String(sh.iface || '').trim();
			var rate = Number(sh.rate_kbps) || 0;
			if (!ifn) return;
			if (wanPhys && ifn === wanPhys) {
				ul = rate;
			} else if (ifn.indexOf('lan') === 0) {
				dl = rate;
			} else if (ifn !== 'detached' && (hasPon || (wanPhys && wanPhys !== ifn))) {
				eth0Fallback = rate;
			} else if (!wanPhys && !ul) {
				ul = rate;
			}
		});
		if (wanDlPipeRate > 0)
			dl = wanDlPipeRate;
		if (!dl && eth0Fallback > 0)
			dl = eth0Fallback;
		return { ul: ul, dl: dl, active: true };
	},

	buildAggregatedClient: function(clients) {
		var agg = {
			mac: 'ALL',
			hostname: _('All active clients summary'),
			ip: (clients.length || 0) + ' ' + _('online devices'),
			policy: 'none',
			is_p2p: false,
			rx_bytes: 0,
			tx_bytes: 0,
			rx_pkts: 0,
			tx_pkts: 0,
			slots: new Array(48).fill(0),
			apps: [],
			cat_summary: []
		};
		var appMap = {};
		var catMap = {};
		(clients || []).forEach(function(c) {
			agg.rx_bytes += Number(c.rx_bytes) || 0;
			agg.tx_bytes += Number(c.tx_bytes) || 0;
			agg.rx_pkts += Number(c.rx_pkts) || 0;
			agg.tx_pkts += Number(c.tx_pkts) || 0;
			if (Array.isArray(c.slots)) {
				for (var i = 0; i < 48; i++)
					agg.slots[i] += Number(c.slots[i]) || 0;
			}
			(c.apps || []).forEach(function(a) {
				var cleanApp = l10nLabel(cleanAppLabel(a.app_name || a.label));
				var cleanCat = l10nName(a.cat_name || _('Other traffic'));
				var cleanLbl = l10nCatApp(cleanCat, cleanApp);
				var key = String(a.cat_id || 0) + ':' + String(a.app_id || 0) + ':' + cleanApp;
				if (!appMap[key]) {
					appMap[key] = {
						app_id: Number(a.app_id) || 0,
						cat_id: Number(a.cat_id) || 0,
						cat_name: cleanCat,
						app_name: cleanApp,
						label: cleanLbl,
						custom: false,
						queue: a.queue,
						hits: 0,
						active_sec: 0,
						bytes: 0
					};
				}
				appMap[key].hits += Number(a.hits) || 0;
				appMap[key].active_sec = Math.max(appMap[key].active_sec, Number(a.active_sec) || 0);
				appMap[key].bytes += Number(a.bytes) || 0;
			});
			(c.cat_summary || []).forEach(function(cs) {
				var cid = Number(cs.cat_id) || 0;
				var ck = String(cid) + ':' + String(cs.name || _('Other traffic'));
				if (!catMap[ck]) {
					catMap[ck] = { cat_id: cid, name: cs.name || _('Other traffic'), active_sec: 0, app_count: 0, bytes: 0 };
				}
				catMap[ck].bytes += Number(cs.bytes) || 0;
				catMap[ck].active_sec = Math.max(catMap[ck].active_sec, Number(cs.active_sec) || 0);
				catMap[ck].app_count = Math.max(catMap[ck].app_count, Number(cs.app_count) || 0);
			});
		});
		agg.apps = Object.keys(appMap).map(function(k) { return appMap[k]; })
			.sort(function(a, b) { return b.bytes - a.bytes; });
		agg.cat_summary = Object.keys(catMap).map(function(k) { return catMap[k]; })
			.sort(function(a, b) { return b.bytes - a.bytes; });
		return agg;
	},

	renderDonutSvg: function(slices, totalBytes, centerTitle, onSliceClick) {
		var size = 204, cx = 102, cy = 102, r = 72;
		var circum = 2 * Math.PI * r;
		var svg = svgEl('svg', { width: size, height: size, viewBox: '0 0 ' + size + ' ' + size });

		svg.appendChild(svgEl('circle', {
			cx: cx, cy: cy, r: r,
			fill: 'none',
			stroke: 'var(--zsqm-bar-track)',
			'stroke-width': 24
		}));

		if (totalBytes > 0 && slices.length > 0) {
			var accOffset = 0;
			slices.forEach(function(sl) {
				var frac = Math.max(0, (Number(sl.bytes) || 0) / totalBytes);
				var dash = frac * circum;
				if (dash > 0.4) {
					var seg = svgEl('circle', {
						cx: cx, cy: cy, r: r,
						fill: 'none',
						stroke: sl.color,
						'stroke-width': 24,
						style: onSliceClick ? 'cursor:pointer;' : '',
						'stroke-dasharray': (Number(dash) || 0).toFixed(2) + ' ' + Math.max(0, (Number(circum) || 0) - (Number(dash) || 0)).toFixed(2),
						'stroke-dashoffset': (-(Number(accOffset) || 0)).toFixed(2),
						transform: 'rotate(-90 ' + cx + ' ' + cy + ')'
					}, [
						svgEl('title', {}, sl.label + _('：') + fmtBytes(sl.bytes) +
							(sl.active_sec ? (' ' + _('· duration') + ' ' + fmtDuration(sl.active_sec)) : '') +
							' (' + (Number(frac) * 100 || 0).toFixed(1) + _('%, click to view category app details)'))
					]);
					if (onSliceClick) {
						seg.addEventListener('click', function() { onSliceClick(sl); });
					}
					svg.appendChild(seg);
					accOffset += dash;
				}
			});
		}

		svg.appendChild(svgEl('text', {
			x: cx, y: cy - 6,
			'text-anchor': 'middle',
			'font-size': '11.5',
			'class': 'zsqm-svg-lbl'
		}, centerTitle || _('Identified traffic')));
		svg.appendChild(svgEl('text', {
			x: cx, y: cy + 15,
			'text-anchor': 'middle',
			'font-size': '15',
			'font-weight': '700',
			'class': 'zsqm-svg-val'
		}, fmtBytes(totalBytes)));

		return svg;
	},

	renderSlotBarsSvg: function(slots, curSlot) {
		var arr = Array.isArray(slots) && slots.length === 48 ? slots : new Array(48).fill(0);
		var maxVal = 0, peakSlot = -1;
		for (var i = 0; i < 48; i++) {
			var v = Number(arr[i]) || 0;
			if (v > maxVal) { maxVal = v; peakSlot = i; }
		}

		var W = 680, H = 148, padL = 8, padR = 8, padT = 14, padB = 26;
		var plotW = W - padL - padR, plotH = H - padT - padB;
		var step = plotW / 48;
		var barW = Math.max(4, step - 3);
		var svg = svgEl('svg', {
			viewBox: '0 0 ' + W + ' ' + H,
			style: 'width:100%;height:auto;display:block;'
		});

		svg.appendChild(svgEl('line', {
			x1: padL, y1: padT + plotH, x2: W - padR, y2: padT + plotH,
			stroke: 'var(--zsqm-border)', 'stroke-width': 1
		}));

		for (var s = 0; s < 48; s++) {
			var bytes = Number(arr[s]) || 0;
			var h = maxVal > 0 ? Math.max(bytes > 0 ? 3 : 1, Math.round((bytes / maxVal) * plotH)) : 1;
			var x = padL + s * step + 1.5;
			var y = padT + plotH - h;
			var isNow = (s === curSlot);
			var fill = isNow ? '#f97316' : (bytes > 0 ? '#3b82f6' : 'var(--zsqm-bar-track)');
			svg.appendChild(svgEl('rect', {
				x: (Number(x) || 0).toFixed(1), y: (Number(y) || 0).toFixed(1),
				width: (Number(barW) || 0).toFixed(1), height: h,
				rx: 2.5, fill: fill
			}, [
				svgEl('title', {}, slotToTimeRange(s) + (isNow ? _('(current slot)') : '') + _('：') + fmtBytes(bytes))
			]));

			if (s % 8 === 0 || s === 47) {
				var hh = Math.floor(s / 2);
				var lbl = s === 47 ? '23:30' : ((hh < 10 ? '0' : '') + hh + ':00');
				svg.appendChild(svgEl('text', {
					x: ((Number(x) || 0) + (Number(barW) || 0) / 2).toFixed(1),
					y: H - 7,
					'text-anchor': 'middle',
					'font-size': '10.5',
					'class': 'zsqm-svg-lbl'
				}, lbl));
			}
		}

		return E('div', {}, [
			svg,
			E('div', { 'class': 'zsqm-muted', 'style': 'display:flex;justify-content:space-between;flex-wrap:wrap;gap:8px;margin-top:4px;font-size:11.5px;' }, [
				E('span', {}, _('Current local slot:') + slotToTimeRange(curSlot || 0) + _('(orange = current, 30 min/bar, in-memory live stats · low-wear optional daily archive)')),
				E('span', {}, peakSlot >= 0 ? (_('Peak slot:') + slotToTimeRange(peakSlot) + ' · ' + fmtBytes(maxVal)) : _('No slot traffic data yet'))
			])
		]);
	},



	renderHeroAndTabs: function() {
		var self = this;
		var st = self.lastStatus || {};
		var cfg = st.config || {};
		var ar = st.autorate || {};
		var ms = self.lastMacSnap || {};
		var hist = self.lastHistory || {};
		var histEntries = Array.isArray(hist.entries) ? hist.entries : [];
		var alerts = self.lastAlerts || {};
		var alertUnacked = Number(alerts.unacked) || 0;
		var ro = self.isReadOnly();
		var hwSqm = (st.experimental_sqm === 'Y');
		var enabled = hwSqm || !!cfg.enabled;
		var queueSplit = enabled && !!cfg.queue_split;
		var totalOaf = (Number(cfg.domain_rules) || 0) + (Number(cfg.sig_rules) || 0);
		var isBalanced = String(cfg.profile || uci.get('sqm-npu', 'wan', 'profile') || 'smart') === 'balanced';
		var dbInfo = describeOafDb(cfg);
		var uciEn = uci.get('sqm-npu', 'wan', 'enabled') === '1';
		var activeRules = (ms.rules || []).filter(function(r) { return !!r.active; }).length;
		var modeText = !enabled
			? _('Disabled · 8-queue even pass-through (4096 B)')
			: (queueSplit
				? (_('OAF queue split active ·') + ' ' + totalOaf + ' ' + _('rules'))
				: (isBalanced
					? _('Balanced pass-through · 8 queues 4096 B')
					: _('Even 8-queue DWRR · waiting for OAF rules')));
		var modeCls = !enabled ? 'zsqm-pill-off' : (queueSplit ? 'zsqm-pill-ok' : 'zsqm-pill-warn');

		var tabs = [
			{
				id: 'overview',
				title: _('1 · Flow Overview'),
				badge: enabled ? (queueSplit ? _('Queue split') : (isBalanced ? _('Balanced pass-through') : _('Even queues'))) : _('Disabled'),
				meta: enabled ? modeText : _('Enable NPU hardware shaping below')
			},
			{
				id: 'behavior',
				title: _('2 · Client Behavior'),
				badge: ((ms.clients || []).length) + ' ' + _('devices'),
				meta: _('App traffic pie · 24h slot stats')
			},
			{
				id: 'schedule',
				title: _('3 · Scheduled Policies'),
				badge: activeRules ? (activeRules + ' ' + _('active')) : _('App-level control'),
				meta: _('App/category control · quotas · evasion guard')
			},
			{
				id: 'rules',
				title: _('4 · App Rules'),
				badge: totalOaf + ' ' + _('rules') + (self.customTextRef && self.customTextRef.dirty ? ' ' + _('· unsaved') : ''),
				meta: dbInfo.present ? (dbInfo.shortText + ' ' + _('· custom .cfg')) : _('External oaf.db · custom .cfg'),
				hasDbIcon: true,
				dbOk: dbInfo.present && dbInfo.valid && dbInfo.enabled
			},
			{
				id: 'flows',
				title: _('5 · Live Flows'),
				badge: (Number(cfg.cap_buckets) || 0) + '/' + (cfg.cap_buckets_max || 2028),
				meta: _('ZCAM/DDR flows · per-flow/MAC limits')
			},
			{
				id: 'config',
				title: _('6 · Settings'),
				badge: enabled ? _('Running') : _('Disabled'),
				meta: _('Bandwidth · queue weights · H-QoS · Autorate')
			},
			{
				id: 'audit',
				title: _('7 · Change Audit'),
				badge: (hist.available === false ? _('Read failed') : (histEntries.length ? (histEntries.length + ' ' + _('entries')) : _('No records'))) +
					(alertUnacked ? (' · ' + alertUnacked + ' ' + _('alerts pending acknowledgement')) : ''),
				meta: _('Alert ack · config diff · weight/limit rollback')
			},
			{
				id: 'drill',
				title: _('8 · Drill Replay'),
				badge: ((self.drillSnaps || []).length) + ' ' + _('snapshots'),
				meta: _('Multi-run compare · scenario replay · import/export')
			}
		];

		/* Rules editing and drill capture intentionally skip polling so a
		 * redraw cannot reset the textarea / selected snapshots. */
		var holdPoll = self.activePanel === 'drill' || self.activePanel === 'rules';
		var freshness = holdPoll
			? (self.lastRefreshTs ? (_('no auto-refresh on this view · last') + ' ' + fmtClock(self.lastRefreshTs)) : _('Manual refresh'))
			: (self.pollPaused
				? _('Refresh paused')
				: (self.pollError ? _('Refresh error') : (_('live ·') + ' ' + (self.lastRefreshTs ? fmtClock(self.lastRefreshTs) : '—'))));
		var freshnessCls = (holdPoll && !self.pollError) ? '' : (self.pollPaused ? ' is-paused' : (self.pollError ? ' is-err' : ''));
		var freshnessTitle = self.pollError
			? (_('Last status read failed:') + self.pollError)
			: (holdPoll ? _('This tab does not auto-refresh to avoid interrupting edits or selection; click "Refresh now" to read the latest status')
				: (self.pollPaused ? _('Auto-refresh paused; use the button on the right to resume') : _('Auto-refresh every ~3 s; shows the last successful read time')));

		var heroSig = [
			enabled ? 1 : 0, queueSplit ? 1 : 0, isBalanced ? 1 : 0, ro ? 1 : 0, alertUnacked,
			(st.warnings || []).length, self.pollPaused ? 1 : 0, self.busyCount > 0 ? 1 : 0,
			(ar && ar.running) ? 1 : 0, dbInfo.present ? 1 : 0, dbInfo.valid ? 1 : 0, dbInfo.enabled ? 1 : 0,
			tabs.map(function(t) { return t.id + '|' + t.title + '|' + t.badge + '|' + t.meta; }).join('~')
		].join('#');
		var heroRoot = E('div', {}, [
			E('div', { 'class': 'zsqm-hero' }, [
				E('div', { 'class': 'zsqm-hero-title' }, [
					E('span', {}, _('ZTE NPU Smart Traffic Shaping Engine')),
					E('span', { 'class': 'zsqm-pill ' + (enabled ? 'zsqm-pill-ok' : (uciEn ? 'zsqm-pill-warn' : 'zsqm-pill-off')) },
						[ enabled ? (_('NPU shaping active ·') + ' ' + (cfg.wan_dev || 'auto')) : (uciEn ? _('Pending Apply / Rolled Back') : _('Disabled')) ]),
					E('span', { 'class': 'zsqm-pill ' + modeCls }, [ modeText ]),
					ro ? E('span', {
						'class': 'zsqm-pill zsqm-pill-warn',
						'title': _('This account is read-only: monitoring, audit and alerts are available; changes require a write-permitted admin group')
					}, _('Read-only')) : '',
					E('span', {
						'class': 'zsqm-pill zsqm-pill-click ' + dbInfo.pillCls,
						'title': dbInfo.detailText + _('(click to open App Rules)'),
						'click': function() {
							self.activePanel = 'rules';
							self.ensureCustomOafLoaded();
							self.refreshActiveView();
						}
					}, [
						dbIconSvg(13),
						E('span', {}, dbInfo.shortText)
					])
				]),
				E('div', { 'class': 'zsqm-btn-row' }, [
					E('button', {
						'type': 'button',
						'class': 'cbi-button cbi-button-action',
						'title': _('Recommend limits from your ISP plan and enable shaping in one step (no built-in rule database)'),
						'click': function() { self.openSetupGuide(); }
					}, _('Setup Guide')),
					E('span', { 'class': 'zsqm-freshness' + freshnessCls, 'title': freshnessTitle }, [ freshness ]),
					self.busyCount > 0 ? E('span', { 'class': 'zsqm-pill zsqm-pill-warn' }, _('Applying…')) : '',
					ar && ar.running ? E('span', { 'class': 'zsqm-pill zsqm-pill-ok' },
						'Autorate ' + (Number(ar.rtt_ms) || 0).toFixed(1) + ' ms (Δ+' + (Number(ar.delta_ms) || 0).toFixed(1) + ' ms)') : '',
					E('button', {
						'type': 'button',
						'class': 'cbi-button',
						'title': self.pollPaused ? _('Resume automatic status polling (~3 s)') : _('Pause auto-refresh and keep the current view'),
						'click': function() {
							self.pollPaused = !self.pollPaused;
							self.refreshActiveView();
						}
					}, self.pollPaused ? _('Resume') : _('Pause'))
				])
			]),
			(st.warnings && st.warnings.length) ? E('div', { 'class': 'zsqm-alertbar', 'role': 'status' }, [
				E('div', { 'class': 'zsqm-alertbar-head' }, [
					E('strong', {}, _('Device Alerts') + (alertUnacked ? (_('（') + alertUnacked + ' ' + _('pending acknowledgement)')) : '')),
					E('button', {
						'type': 'button', 'class': 'cbi-button zsqm-btn-sm',
						'click': function() {
							self.activePanel = 'audit';
							self.refreshActiveView();
							return self.fetchPanelData(false);
						}
					}, _('View alert history & acknowledge'))
				])
			].concat((st.warnings || []).map(function(w) {
				return E('div', { 'class': 'zsqm-alertbar-item' }, [ iconSvg('alert', 15, 'zsqm-alertbar-ico'), E('span', {}, [ l10nWarning(w) ]) ]);
			}))) : '',
			self.renderFeedbackBar(),
			self.renderStaleBar(),
			E('div', { 'class': 'zsqm-nav', 'role': 'tablist', 'aria-label': _('SQM tabs') }, tabs.map(function(t) {
				var active = (self.activePanel === t.id);
				return E('div', {
					'class': 'zsqm-tab' + (active ? ' is-active' : ''),
					'data-panel': t.id,
					'role': 'tab',
					'aria-selected': active ? 'true' : 'false',
					'tabindex': active ? '0' : '-1',
					'keydown': function(ev) {
						if (ev.key === 'Enter' || ev.key === ' ') {
							ev.preventDefault();
							ev.currentTarget.click();
						}
					},
					'click': function() {
						self.activePanel = t.id;
						if (t.id === 'rules')
							self.ensureCustomOafLoaded();
						self.refreshActiveView();
						if (t.id === 'audit' ||
						    (t.id === 'flows' && !self.lastConns) ||
						    (t.id === 'behavior' && self.histRangeMode !== 'today') ||
						    (t.id !== 'behavior' && self.histRangeMode !== 'today'))
							self.fetchPanelData(false);
					}
				}, [
					E('div', { 'class': 'zsqm-tab-head' }, [
						E('span', { 'class': 'zsqm-tab-title' }, t.title),
						E('span', { 'class': 'zsqm-text-accent zsqm-tab-badge', 'style': 'font-size:11px;font-weight:600;' }, t.badge)
					]),
					E('div', { 'class': 'zsqm-tab-meta', 'title': t.meta }, t.hasDbIcon ? [
						E('span', { 'class': 'zsqm-inline-meta ' + (t.dbOk ? 'zsqm-text-ok' : '') }, [
							dbIconSvg(12),
							E('span', {}, t.meta)
						])
					] : t.meta)
				]);
			}))
		]);
		heroRoot.__zsqmSig = heroSig;
		heroRoot.__zsqmLive = {
			text: freshness,
			cls: freshnessCls,
			title: freshnessTitle
		};
		return heroRoot;
	},


	renderOverviewPanel: function() {
		var self = this;
		var st = self.lastStatus || {};
		var cfg = st.config || {};
		var cnt = st.counters || {};
		var ar = st.autorate || {};
		var qs = Array.isArray(st.queues) ? st.queues : [];
		var ms = self.lastMacSnap || {};
		var rates = self.resolveShaperRates(st);
		var hwSqm = (st.experimental_sqm === 'Y');
		var enabled = hwSqm || !!cfg.enabled;
		var queueSplit = enabled && !!cfg.queue_split;
		var totalOaf = (Number(cfg.domain_rules) || 0) + (Number(cfg.sig_rules) || 0);
		var capUsed = Number(cfg.cap_buckets) || 0;
		var capMax = Number(cfg.cap_buckets_max) || 2028;
		var capPct = capMax > 0 ? Math.min(100, Math.round(capUsed * 100 / capMax)) : 0;

		var totalBytes = 0;
		var maxQueueBytes = 0;
		qs.forEach(function(q) {
			var qb = Number(q && q.bytes) || 0;
			totalBytes += qb;
			if (qb > maxQueueBytes) maxQueueBytes = qb;
		});

		var weightsStr = uci.get('sqm-npu', 'wan', 'wan_weights') || '245760 65536 65536 16384 16384 16384 4096 1536';
		var uciWeights = Array.isArray(cfg.uci_weights) && cfg.uci_weights.length === 8
			? cfg.uci_weights.map(function(x) { return Number(x) || 16384; })
			: weightsStr.trim().split(/[\s,]+/).map(function(x) { return parseInt(x, 10) || 16384; });
		while (uciWeights.length < 8) uciWeights.push(16384);
		var curWeights = [];
		var presetBasis = [];
		for (var wi = 0; wi < 8; wi++) {
			var draftW = self.weightDraft ? parseInt(self.weightDraft[wi], 10) : 0;
			var liveW = (qs[wi] && Number(qs[wi].weight) > 0) ? Number(qs[wi].weight) : 0;
			curWeights.push(draftW > 0 ? draftW : (queueSplit && liveW > 0 ? liveW : 4096));
			presetBasis.push(draftW > 0 ? draftW : (queueSplit && liveW > 0 ? liveW : uciWeights[wi]));
		}
		var activePresetId = matchWeightPreset(presetBasis, (cfg.strict_mask != null ? Number(cfg.strict_mask) : (cfg.strict_q0 ? 1 : 0)) || 0);

		var appHits = Array.isArray(st.app_hits) ? st.app_hits : [];
		/* 优先用 mac-snap 每终端 apps[] 按应用合并；无客户端数据时回退 status.app_hits */
		var appRank = buildAppRankPlan(appHits, (ms && Array.isArray(ms.clients)) ? ms.clients : []);
		var dbInfo = describeOafDb(cfg);
		var isBalanced = String(cfg.profile || uci.get('sqm-npu', 'wan', 'profile') || 'smart') === 'balanced';
		var dsBtText = describeDsBtStatus(cfg, queueSplit);

		return E('div', {}, [
			this.renderGuideCallout(),
			E('div', { 'class': 'zsqm-kpis' }, [
				E('div', { 'class': 'zsqm-card' }, [
					E('div', { 'class': 'zsqm-kpi-lbl' }, _('Queue Scheduling')),
					E('div', { 'class': 'zsqm-kpi-val' },
						queueSplit ? _('OAF queue split active') : (isBalanced && enabled ? _('Balanced pass-through (4096 B)') : _('8-queue even (4096 B)'))),
					E('div', { 'class': 'zsqm-kpi-foot' },
						!enabled
							? _('Shaping disabled: 5-tuple hashing spreads flows evenly over Q0–Q7')
							: (queueSplit
								? ((dsBtText ? (dsBtText + ' · ') : '') + _('PLCR buckets') + ' ' + (cfg.cap_buckets || 0) + '/' + (cfg.cap_buckets_max || 2028))
								: (isBalanced
									? _('Switched manually to balanced pass-through (rules stay on disk; switch back to smart priority to restore the split)')
									: _('No OAF rules loaded: even 8-queue pass-through, only aggregate/host limits apply'))))
				]),
				E('div', { 'class': 'zsqm-card' }, [
					E('div', { 'class': 'zsqm-kpi-lbl' }, _('Zero built-in rules · external OAF engine')),
					E('div', { 'class': 'zsqm-kpi-val' }, totalOaf + ' ' + _('active rules')),
					E('div', { 'class': 'zsqm-kpi-foot' }, [
						E('span', {
							'class': 'zsqm-inline-meta ' + (dbInfo.present && dbInfo.valid && dbInfo.enabled ? 'zsqm-text-ok' : (dbInfo.present && !dbInfo.valid ? 'zsqm-text-err' : ''))
						}, [
							dbIconSvg(13),
							E('span', {}, dbInfo.kpiText)
						]),
						E('span', {}, ' ' + _('· custom') + ' ' + (cfg.custom_oaf_lines || 0) + ' ' + _('rows'))
					])
				]),
				E('div', { 'class': 'zsqm-card' }, [
					E('div', { 'class': 'zsqm-kpi-lbl' }, _('UL/DL Hardware Shaping & L4S')),
					E('div', { 'class': 'zsqm-kpi-val' },
						[ rates.active ? ('↑ ' + fmtKbps(rates.ul) + ' · ↓ ' + fmtKbps(rates.dl)) : _('Disabled (hardware line rate)') ]),
					E('div', { 'class': 'zsqm-kpi-foot' },
						[ (ar && ar.running
							? ('Autorate [' + (ar.state || 'hold') + '] · RTT ' + (Number(ar.rtt_ms) || 0).toFixed(1) + ' ms')
							: (_('interface') + ' ' + (cfg.wan_phys ? (cfg.wan_dev + ' (' + cfg.wan_phys + ((cfg.wan_is_usb || /^usb/.test(cfg.wan_phys)) ? ' ' + _('· 1 Gbps hardware loopback') : '') + ')') : (cfg.wan_dev || _('Auto-detect'))))) +
						(enabled && rates.dl > 0
							? (cfg.dl_pipe_mode === 'ssch' ? ' · LAN SSCH' : (' · PLCR4095' + (cfg.ecn_ce_mark !== false ? (' L4S-ECN(' + (cfg.ecn_cir_pct || 85) + '%)') : '')))
							: '') ])
				]),
				E('div', { 'class': 'zsqm-card' }, [
					E('div', { 'class': 'zsqm-kpi-lbl' }, _('Hardware Token Buckets & Client Control')),
					E('div', { 'class': 'zsqm-kpi-val' },
						((st.host_limits || []).length + (st.app_limits || []).length) + ' ' + _('hardware limits')),
					E('div', { 'class': 'zsqm-kpi-foot' },
						_('host limit') + ' ' + ((st.host_limits || []).length) + ' ' + _('· application limits') + ' ' + ((st.app_limits || []).length) + ' ' + _('· online clients') + ' ' + ((ms.clients || []).length) + ' ' + _('devices') +
						' ' + _('· shaping buckets') + ' ' + capUsed + '/' + capMax + ' (' + capPct + '%)' +
						'')
				])
			]),

			E('div', { 'class': 'zsqm-card', 'style': 'margin-bottom:14px;' }, [
				E('div', { 'class': 'zsqm-sec-hd' }, [
					E('div', {}, [
					E('div', { 'class': 'zsqm-sec-title' },
						queueSplit ? _('Q0–Q7 Hardware Queue Traffic & Live Weight Tuning') : _('Q0–Q7 Hardware Queue Traffic (currently even 4096 B queues)')),
					E('div', { 'class': 'zsqm-muted', 'style': 'margin-top:2px;' },
						_('Basis: cumulative queue bytes (reset by "Reset Counters") · bar length is normalized to the busiest queue for comparison · right column shows DWRR weight or 4096 B cap'))
				]),
					E('div', { 'class': 'zsqm-btn-row' }, WEIGHT_PRESETS.map(function(pr) {
						var isActive = (activePresetId === pr.id);
						return E('button', {
							'type': 'button',
							'class': 'cbi-button zsqm-btn-sm' + (isActive ? ' cbi-button-action' : ''),
							'aria-pressed': isActive ? 'true' : 'false',
							'click': function() {
								self.weightDraft = pr.weights.slice();
								self.refreshActiveView(true);
								return self.applyWeightsHot(self.weightDraft);
							}
						}, pr.label);
					}).concat([
						E('button', {
							'type': 'button',
							'class': 'cbi-button cbi-button-reset zsqm-btn-sm',
							'click': function() {
								return self.runCtlAndRefresh(['reset-stats'], _('SQM telemetry counters reset.'));
							}
						}, _('Reset Counters'))
					]))
				]),
				E('div', {}, QUEUE_META.map(function(qm, idx) {
					var qd = qs[idx] || { flows: 0, pkts: 0, bytes: 0, weight: curWeights[idx] };
					var b = Number(qd.bytes) || 0;
					var pct = totalBytes > 0 ? Math.min(100, (b * 100) / totalBytes) : 0;
					var barPct = maxQueueBytes > 0 ? Math.min(100, (b * 100) / maxQueueBytes) : 0;
					var sMask = (cfg.strict_mask != null ? Number(cfg.strict_mask) : (cfg.strict_q0 ? 1 : 0)) || 0;
					var isSp = queueSplit && ((sMask & (1 << idx)) !== 0);
					return E('div', { 'class': 'zsqm-qrow' }, [
						E('div', { 'style': 'display:flex;align-items:center;gap:7px;font-weight:600;' }, [
							E('span', { 'style': 'width:9px;height:9px;border-radius:50%;background:' + qm.color + ';display:inline-block;' }),
							E('span', {}, qm.name)
						]),
						E('div', {}, [
							E('div', { 'class': 'zsqm-bar-bg' }, [
								E('div', {
									'class': 'zsqm-bar-fill',
									'style': 'width:' + (Number(barPct) || 0).toFixed(1) + '%;background:' + qm.color + ';'
								})
							])
						]),
						E('div', { 'style': 'text-align:right;font-variant-numeric:tabular-nums;' },
							fmtBytes(b) + ' (' + (Number(pct) || 0).toFixed(0) + '%)'),
						E('div', { 'class': 'zsqm-muted', 'style': 'text-align:right;font-size:11.5px;' },
							!queueSplit ? _('Even 4096 B') : (isSp ? _('SP strict priority') : (_('quantum') + ' ' + (curWeights[idx] || 16384))))
					]);
				}))
			]),

			E('div', { 'class': 'zsqm-card' }, [
				E('div', { 'class': 'zsqm-sec-hd' }, [
					E('div', { 'class': 'zsqm-sec-title' }, _('Live OAF Rule Hit Ranking (category · app name)')),
					E('span', { 'class': 'zsqm-muted' },
						_('domain match') + ' ' + (cnt.dpi_sni || 0) + ' (QUIC ' + (cnt.dpi_quic_sni || 0) + _(') · L7 signature match') + ' ' + (cnt.dpi_sig || 0) +
						' ' + _('· hardware elephant/PCDN demotion') + ' ' + ((Number(cnt.demotions_elephant) || 0) + (Number(cnt.demotions_retroactive) || 0)) +
						(appRank.mode === 'merge'
							? (' ' + _('· merged') + ' ' + appRank.items.length + ' ' + _('applications /') + ' ' + appRank.clientCount + ' ' + _('clients'))
							: (appRank.mode === 'legacy' ? ' ' + _('· device-wide aggregate (no per-client breakdown)') : '')))
				]),
				appRank.items.length ? E('div', { 'class': 'zsqm-chips' }, appRank.items.slice(0, 24).map(function(item) {
					var cardTitle = appRankTitle(item);
					var queueTxt = appRankQueueText(item.queues);
					var termText = item.clientCount > 0 ? (item.clientCount + ' ' + _('clients')) : '';
					return E('span', {
						'class': 'zsqm-chip',
						'style': 'cursor:pointer;',
						'title': (appRank.mode === 'merge'
							? (_('Click to view "') + cardTitle + _('" in') + ' ' + item.clientCount + ' ' + _('clients (flows / active time / bytes / queue); the dialog can apply an NPU hardware rate limit'))
							: _('Click to view "') + cardTitle + _('" global hit details and set an NPU PLCR-4K hardware limit')),
						'click': function() { self.openAppUsageModal(item, appRank.mode); }
					}, [
						appIconEl(item.appId),
						E('strong', {}, [appRankTextNode(cardTitle)]),
						E('span', { 'class': 'zsqm-text-accent', 'style': 'font-weight:600;' }, queueTxt),
						E('span', { 'class': 'zsqm-muted' }, fmtCompactNum(item.totalHits) + ' ' + _('flows')),
						termText ? E('span', { 'class': 'zsqm-muted' }, termText) : null,
						(appRank.mode === 'merge' && item.totalBytes > 0)
							? E('span', { 'class': 'zsqm-muted', 'style': 'font-variant-numeric:tabular-nums;' }, fmtBytes(item.totalBytes))
							: null
					].filter(function(x) { return x != null; }));
				})) : E('div', { 'class': 'zsqm-muted' },
					queueSplit
						? _('No app hits yet. Traffic matching OAF rules will appear here live.')
						: _('No OAF rules loaded or shaping inactive (zero-built-in mode: all traffic is hashed by 5-tuple across Q0–Q7).'))
			]),
			this.renderGlossaryCard()
		]);
	},

	renderBehaviorPanel: function() {
		var self = this;
		var ms = self.lastMacSnap || { clients: [], cur_slot: 0 };
		var clients = Array.isArray(ms.clients) ? ms.clients : [];
		var hist = (ms.history && typeof ms.history === 'object') ? ms.history : {};
		var clockSynced = !!(hist.today && hist.today.indexOf('0000-') !== 0 && hist.today >= '2024-01-01');
		var today = resolveSafeTodayYmd(hist);
		var dates = Array.isArray(hist.dates) ? hist.dates : [];
		var daily = Array.isArray(hist.daily) ? hist.daily : [];
		var histEnabled = hist.enabled !== false;
		var flushMin = (hist.flush_min !== undefined) ? Number(hist.flush_min) : 360;
		var retainDays = Number(hist.retain_days) || 30;
		var rangeLabel = (hist.range_start && hist.range_end)
			? (hist.range_start === hist.range_end ? hist.range_start : (hist.range_start + ' ~ ' + hist.range_end))
			: today;
		var isMultiDay = daily.length > 1;
		var allEntry = self.buildAggregatedClient(clients);
		allEntry.ip = (clients.length || 0) + ' ' + _('clients');

		var activeClient = allEntry;
		if (self.selectedMac !== 'ALL') {
			var found = clients.find(function(c) { return c.mac === self.selectedMac; });
			if (found) activeClient = found;
			else self.selectedMac = 'ALL';
		}

		var selectPreset = function(mode) {
			self.histRangeMode = mode;
			if (mode === 'today') {
				self.histStart = today;
				self.histEnd = today;
			} else if (mode === '7d') {
				self.histStart = shiftYmd(today, -6);
				self.histEnd = today;
			} else if (mode === '30d') {
				self.histStart = shiftYmd(today, -29);
				self.histEnd = today;
			} else {
				if (!self.histStart) self.histStart = dates.length ? dates[0] : shiftYmd(today, -6);
				if (!self.histEnd) self.histEnd = today;
				self.refreshActiveView();
				return;
			}
			self.fetchPanelData();
		};

		var customStartIn = E('input', {
			'class': 'zsqm-date-in',
			'type': 'date',
			'value': self.histStart || (dates.length ? dates[0] : today),
			'change': function(ev) { self.histStart = ev.target.value; }
		});
		var customEndIn = E('input', {
			'class': 'zsqm-date-in',
			'type': 'date',
			'value': self.histEnd || today,
			'change': function(ev) { self.histEnd = ev.target.value; }
		});

		var histStatusText = histEnabled
			? (_('UBIFS low-wear archive: stored') + ' ' + (Number(hist.days_count) || dates.length) + ' ' + _('days ·') + ' ' +
			   fmtBytes(hist.storage_bytes || 0) + ' · ' + fmtFlushInterval(flushMin) +
			   ' ' + _('/ saved on shutdown (keeping') + ' ' + retainDays + ' ' + _('days · last') + ' ' + fmtHistTs(hist.last_flush_ts) +
			   (clockSynced ? '' : ' ' + _('· archive cleanup starts after NTP sync')) + _('）'))
			: _('UBIFS history archive disabled (only current-boot memory records; enable under "Advanced" below)');

		var histBar = E('div', { 'class': 'zsqm-card', 'style': 'margin-bottom:14px;' }, [
			E('div', { 'class': 'zsqm-hist-bar', 'style': 'margin-bottom:0;' }, [
				E('div', { 'class': 'zsqm-btn-row' }, [
					E('span', { 'class': 'zsqm-text-sec', 'style': 'font-size:12.5px;font-weight:700;' }, _('Query date:')),
					E('button', {
						'type': 'button',
						'class': 'cbi-button zsqm-btn-sm' + (self.histRangeMode === 'today' ? ' cbi-button-action' : ''),
						'click': function() { selectPreset('today'); }
					}, _('Today')),
					E('button', {
						'type': 'button',
						'class': 'cbi-button zsqm-btn-sm' + (self.histRangeMode === '7d' ? ' cbi-button-action' : ''),
						'click': function() { selectPreset('7d'); }
					}, _('Last 7 days')),
					E('button', {
						'type': 'button',
						'class': 'cbi-button zsqm-btn-sm' + (self.histRangeMode === '30d' ? ' cbi-button-action' : ''),
						'click': function() { selectPreset('30d'); }
					}, _('Last 30 days')),
					E('button', {
						'type': 'button',
						'class': 'cbi-button zsqm-btn-sm' + (self.histRangeMode === 'custom' ? ' cbi-button-action' : ''),
						'click': function() { selectPreset('custom'); }
					}, _('Custom range')),
					self.histRangeMode === 'custom' ? E('span', { 'class': 'zsqm-btn-row', 'style': 'gap:6px;' }, [
						customStartIn,
						E('span', { 'class': 'zsqm-muted' }, _('to')),
						customEndIn,
						E('button', {
							'type': 'button',
							'class': 'cbi-button cbi-button-apply zsqm-btn-sm',
							'click': function() {
								var sv = String(customStartIn.value || '').trim();
								var ev = String(customEndIn.value || '').trim();
								if (!/^\d{4}-\d{2}-\d{2}$/.test(sv) || !/^\d{4}-\d{2}-\d{2}$/.test(ev) || sv > ev) {
									ui.addNotification(null, E('p', {}, _('Select a valid date range (start must not be after end).')), 'warning');
									return;
								}
								self.histStart = sv;
								self.histEnd = ev;
								self.fetchPanelData();
							}
						}, _('Query'))
					]) : ''
				]),
				E('div', { 'class': 'zsqm-btn-row' }, [
					E('button', {
						'type': 'button',
						'class': 'cbi-button zsqm-btn-sm',
						'click': function() {
							if (self.isReadOnly()) {
								self.setFeedback('warn', _('This account is read-only'), _('Cannot archive behavior history manually.'));
								self.refreshActiveView(true);
								return;
							}
							return fs.exec('/usr/sbin/sqm-npu-ctl', self.withSession(['hist-flush', '--force'])).then(function(res) {
								if (res && res.code !== 0)
									throw new Error((res.stderr || res.stdout || '').trim() || ('exit ' + res.code));
								var info = {};
								try { info = JSON.parse(res.stdout || '{}'); } catch (e) {}
								ui.addTimeLimitedNotification(null, E('p', {},
									info.flushed
										? _('Unsaved behavior stats safely written to NAND (UBIFS sparse compression).')
										: _('No new unsaved traffic or history archive disabled; write skipped to protect flash.')), 3500, 'notice');
								return self.fetchPanelData();
							}).catch(function(err) {
								ui.addNotification(null, E('p', {}, [_('Archive write failed:') + (err && err.message ? err.message : String(err))]), 'danger');
							});
						}
					}, _('Flush Now')),
					E('button', {
						'type': 'button',
						'class': 'cbi-button cbi-button-remove zsqm-btn-sm',
						'click': function() { self.openHistClearModal(); }
					}, _('Clean by Date'))
				])
			]),
			E('div', { 'class': 'zsqm-muted', 'style': 'margin-top:8px;' },
				_('Current range:') + rangeLabel + ' · ' + histStatusText),
			isMultiDay ? E('div', { 'class': 'zsqm-day-strip' }, daily.map(function(d) {
				var tot = (Number(d.rx_bytes) || 0) + (Number(d.tx_bytes) || 0);
				return E('span', {
					'class': 'zsqm-day-pill',
					'title': _('click to view individually') + ' ' + d.date + ' ' + _('client behavior profile'),
					'click': function() {
						self.histRangeMode = 'custom';
						self.histStart = d.date;
						self.histEnd = d.date;
						self.fetchPanelData();
					}
				}, [
					E('strong', {}, String(d.date || '').slice(5)),
					E('span', { 'class': 'zsqm-muted' }, fmtBytes(tot))
				]);
			})) : ''
		]);

		/* Maintain stable client ordering so rows never jump under user cursor during 3s polls */
		var clientByMac = {};
		clients.forEach(function(c) { if (c && c.mac) clientByMac[c.mac] = c; });
		if (!Array.isArray(self.clientOrderKeys) || !self.clientOrderKeys.length) {
			self.clientOrderKeys = clients.slice().sort(function(a, b) {
				var tb = ((Number(b.rx_bytes) || 0) + (Number(b.tx_bytes) || 0)) -
				         ((Number(a.rx_bytes) || 0) + (Number(a.tx_bytes) || 0));
				return tb !== 0 ? tb : String(a.mac || '').localeCompare(String(b.mac || ''));
			}).map(function(c) { return c.mac; });
		} else {
			var kept = self.clientOrderKeys.filter(function(m) { return !!clientByMac[m]; });
			clients.forEach(function(c) {
				if (c && c.mac && kept.indexOf(c.mac) < 0)
					kept.push(c.mac);
			});
			self.clientOrderKeys = kept;
		}
		var orderedClients = self.clientOrderKeys.map(function(m) { return clientByMac[m]; }).filter(Boolean);

		var rawItems = (self.pieDimension === 'cat')
			? (activeClient.cat_summary || []).map(function(cs) {
				return {
					cat_id: Number(cs.cat_id) || 0,
					cat_name: l10nName(cs.name || _('Other traffic')),
					label: l10nName(cs.name || _('Other traffic')),
					active_sec: Number(cs.active_sec) || 0,
					app_count: Number(cs.app_count) || 0,
					bytes: Number(cs.bytes) || 0
				};
			})
			: (activeClient.apps || []).map(function(ap) {
				var cleanApp = l10nLabel(l10nLabel(cleanAppLabel(ap.app_name || ap.label)));
				return {
					app_id: Number(ap.app_id) || 0,
					cat_id: Number(ap.cat_id) || 0,
					cat_name: l10nName(ap.cat_name || _('Other traffic')),
					app_name: cleanApp,
					label: l10nCatApp(ap.cat_name || _('Other traffic'), cleanApp),
					active_sec: Number(ap.active_sec) || 0,
					bytes: Number(ap.bytes) || 0,
					queue: ap.queue,
					hits: ap.hits
				};
			});

		var totalRecognized = 0;
		rawItems.forEach(function(it) { totalRecognized += it.bytes; });
		var slices = rawItems.filter(function(it) { return it.bytes > 0; }).slice(0, 12).map(function(it, i) {
			return Object.assign({}, it, { color: PIE_PALETTE[i % PIE_PALETTE.length] });
		});

		var catSumById = {};
		(activeClient.cat_summary || []).forEach(function(cs) {
			catSumById[Number(cs.cat_id) || 0] = cs;
		});

		var renderPolicyBadge = function(c) {
			if (c.policy === 'block') return E('span', { 'class': 'zsqm-badge zsqm-b-blk' }, _('Blocked'));
			if (c.policy === 'low')   return E('span', { 'class': 'zsqm-badge zsqm-b-low' }, _('Rate limited'));
			if (c.policy === 'vip')   return E('span', { 'class': 'zsqm-badge zsqm-b-vip' }, _('VIP priority'));
			if (c.policy === 'queue') return E('span', { 'class': 'zsqm-badge zsqm-b-vip' }, _('Queue pinned'));
			if (c.quota_hit)          return E('span', { 'class': 'zsqm-badge zsqm-b-low' }, _('Quota hit'));
			if (c.is_pcdn)            return E('span', { 'class': 'zsqm-badge zsqm-b-blk' }, _('High-upload PCDN'));
			if (c.is_p2p)             return E('span', { 'class': 'zsqm-badge zsqm-b-p2p' }, _('P2P active'));
			return '';
		};

		var devSection = self.buildDeviceListSection(allEntry, orderedClients);
		var devListEl = devSection.list;
		devListEl.addEventListener('scroll', function(ev) {
			self.devListScrollTop = ev.target.scrollTop;
			self.devListHoldUntil = Date.now() + 2500;
		}, { passive: true });
		devListEl.addEventListener('mouseenter', function() {
			self.devListHovered = true;
		});
		devListEl.addEventListener('mouseleave', function() {
			self.devListHovered = false;
			self.devListHoldUntil = Date.now() + 800;
		});
		devListEl.addEventListener('pointerdown', function() {
			self.devListHoldUntil = Date.now() + 2500;
		});
		devListEl.addEventListener('pointercancel', function() {
			self.devListHovered = false;
		});
		devListEl.addEventListener('touchstart', function() {
			self.devListHoldUntil = Date.now() + 3000;
		}, { passive: true });

		var handleCategoryOrAppClick = function(sl) {
			self.openCategoryAppsModal(sl.cat_id || 0, sl.cat_name || sl.label, activeClient);
		};

		return E('div', {}, [
			histBar,
			E('div', { 'class': 'zsqm-mac-layout' }, [
				E('div', { 'class': 'zsqm-card' }, [
					E('div', { 'class': 'zsqm-sec-hd' }, [
						E('div', { 'class': 'zsqm-sec-title' }, _('Client Devices')),
						E('div', { 'style': 'display:flex;gap:4px;' }, [
							E('button', {
								'type': 'button',
								'class': 'cbi-button zsqm-btn-sm',
								'title': _('Re-sort list by current cumulative traffic'),
								'click': function() {
									self.clientOrderKeys = null;
									self.refreshActiveView();
								}
							}, _('Re-sort')),
							E('button', {
								'type': 'button',
								'class': 'cbi-button cbi-button-reset zsqm-btn-sm',
								'click': function() {
									return self.runCtlAndRefresh(['mac-clear', 'all'], _('Cleared today\'s behavior stats for all clients (history archive unaffected).'));
								}
							}, _('Clear Today'))
						])
					]),
					devSection.toolbar,
					devListEl
				]),

				E('div', { 'class': 'zsqm-behavior-right', 'style': 'display:flex;flex-direction:column;gap:14px;' }, [
					E('div', { 'class': 'zsqm-card' }, [
						E('div', { 'class': 'zsqm-sec-hd' }, [
							E('div', {}, [
								E('div', { 'class': 'zsqm-sec-title' },
									[(activeClient.hostname || activeClient.ip || activeClient.mac) + ' ' + _('— application traffic and active-time profile')]),
								E('div', { 'class': 'zsqm-muted' },
									[ activeClient.mac === 'ALL'
										? (_('range') + ' ' + rangeLabel + ' ' + _('· click any category or pie slice to view its applications, usage time and traffic, and apply a rate limit or policy'))
										: ('MAC: ' + activeClient.mac + ' · IP: ' + (activeClient.ip || '-') + ' ' + _('· total traffic') + ' ' + fmtBytes((Number(activeClient.rx_bytes) || 0) + (Number(activeClient.tx_bytes) || 0)) + _('(click any category to view per-app time)')) ])
							]),
							E('div', { 'class': 'zsqm-btn-row' }, [
								E('button', {
									'type': 'button',
									'class': 'cbi-button zsqm-btn-sm' + (self.pieDimension === 'app' ? ' cbi-button-action' : ''),
									'click': function() { self.pieDimension = 'app'; self.refreshActiveView(); }
								}, _('By Category · App')),
								E('button', {
									'type': 'button',
									'class': 'cbi-button zsqm-btn-sm' + (self.pieDimension === 'cat' ? ' cbi-button-action' : ''),
									'click': function() { self.pieDimension = 'cat'; self.refreshActiveView(); }
								}, _('By Category')),
								activeClient.mac !== 'ALL' ? E('button', {
									'type': 'button',
									'class': 'cbi-button cbi-button-apply zsqm-btn-sm',
									'click': function() {
										self.openMacPolicyModal(activeClient.mac, activeClient.hostname || activeClient.ip);
									}
								}, _('Configure app-level control and quota')) : '',
								activeClient.mac !== 'ALL' ? E('button', {
									'type': 'button',
									'class': 'cbi-button zsqm-btn-sm',
									'click': function() {
										return self.runCtlAndRefresh(['mac-clear', activeClient.mac], _('Cleared today\'s behavior stats for this client.'));
									}
								}, _('Clear Today (this client)')) : ''
							])
						]),

						E('div', { 'class': 'zsqm-pie-grid' }, [
							self.renderDonutSvg(slices, totalRecognized,
								self.pieDimension === 'cat' ? _('Category total') : _('App total'),
								handleCategoryOrAppClick),
							slices.length ? E('div', {}, slices.map(function(sl) {
								var pct = totalRecognized > 0 ? (((Number(sl.bytes) || 0) * 100) / (Number(totalRecognized) || 1)).toFixed(1) : '0.0';
								return E('div', {
									'class': 'zsqm-legend-row zsqm-legend-click',
									'title': _('Click to view "') + (sl.cat_name || sl.label) + _('" category: active time, traffic and limits for all apps'),
									'click': function() { handleCategoryOrAppClick(sl); }
								}, [
									E('div', { 'style': 'display:flex;align-items:center;gap:8px;min-width:0;' }, [
										E('span', { 'style': 'width:10px;height:10px;border-radius:3px;flex-shrink:0;background:' + sl.color + ';' }),
										E('span', { 'style': 'font-weight:600;overflow:hidden;text-overflow:ellipsis;white-space:nowrap;' }, [sl.label]),
										sl.queue !== undefined ? E('span', { 'class': 'zsqm-text-accent', 'style': 'font-size:11px;font-weight:600;' }, 'Q' + sl.queue) : '',
										sl.active_sec > 0 ? E('span', { 'class': 'zsqm-text-teal', 'style': 'font-size:11px;font-weight:600;' }, fmtDuration(sl.active_sec)) : ''
									]),
									E('div', { 'style': 'display:flex;align-items:center;gap:6px;white-space:nowrap;font-variant-numeric:tabular-nums;' }, [
										E('span', {}, fmtBytes(sl.bytes) + ' · ' + pct + '%'),
										sl.app_id > 0 ? E('button', {
											'type': 'button',
											'class': 'cbi-button zsqm-btn-sm',
											'click': function(ev) {
												ev.stopPropagation();
												self.openAppLimitModal({
													app_id: sl.app_id,
													cat_id: sl.cat_id || 0,
													name: sl.app_name || sl.label,
													mac: activeClient.mac !== 'ALL' ? activeClient.mac : 'any',
													hostname: activeClient.mac !== 'ALL' ? activeClient.hostname : ''
												});
											}
										}, _('Limit')) : ''
									])
								]);
							})) : E('div', { 'class': 'zsqm-muted' },
								_('No classified app traffic in this range. Gaming, video, social or download traffic will populate categories and time profiles automatically.'))
						]),

						/* 12-Category Clickable Overview Tiles (click any category to inspect per-app active duration & traffic) */
						E('div', { 'style': 'margin-top:14px;padding-top:12px;border-top:1px solid var(--zsqm-border-soft);' }, [
							E('div', { 'style': 'display:flex;justify-content:space-between;align-items:center;flex-wrap:wrap;gap:6px;margin-bottom:4px;' }, [
								E('span', { 'class': 'zsqm-text-sec', 'style': 'font-size:12.5px;font-weight:700;' }, _('App Time & Traffic by Category (click a category to view per-app time and limits)')),
								E('span', { 'class': 'zsqm-muted' }, _('Supports per-app / per-category hardware limits and quotas'))
							]),
							E('div', { 'class': 'zsqm-cat-grid' }, ALL_CAT_DEFS.map(function(cd) {
								var cs = catSumById[cd.id] || { bytes: 0, active_sec: 0, app_count: 0 };
								var hasData = (Number(cs.bytes) || 0) > 0;
								return E('div', {
									'class': 'zsqm-cat-tile',
									'click': function() { self.openCategoryAppsModal(cd.id, cd.name, activeClient); }
								}, [
									E('div', { 'style': 'display:flex;justify-content:space-between;align-items:center;gap:4px;' }, [
										E('span', { 'style': 'display:inline-flex;align-items:center;gap:6px;font-weight:700;font-size:12.5px;color:var(--zsqm-text);' }, [
											E('span', { 'style': 'width:8px;height:8px;border-radius:50%;background:' + cd.color + ';' }),
											cd.name
										]),
										E('span', { 'class': hasData ? 'zsqm-text-accent' : 'zsqm-muted', 'style': 'font-size:11px;font-weight:600;' },
											(cs.app_count || 0) + ' ' + _('apps ›'))
									]),
									E('div', { 'style': 'display:flex;justify-content:space-between;align-items:baseline;margin-top:5px;font-size:11.5px;' }, [
										E('span', { 'class': hasData ? 'zsqm-text-teal' : 'zsqm-muted', 'style': 'font-weight:600;' },
											hasData ? fmtDuration(cs.active_sec || 0) : _('0s')),
										E('strong', { 'class': hasData ? '' : 'zsqm-muted', 'style': (hasData ? 'color:var(--zsqm-text);' : '') + 'font-variant-numeric:tabular-nums;' },
											fmtBytes(cs.bytes || 0))
									])
								]);
							}))
						])
					]),

					E('div', { 'class': 'zsqm-card' }, [
						E('div', { 'class': 'zsqm-sec-hd' }, [
							E('div', { 'class': 'zsqm-sec-title' },
								isMultiDay
									? _('Accumulated 24h active-slot distribution for selected days (48 half-hour slots)')
									: _('24h Active-Slot Traffic Distribution (48 half-hour slots)'))
						]),
						self.renderSlotBarsSvg(activeClient.slots, ms.cur_slot || 0)
					])
				])
			])
		]);
	},

	openHistClearModal: function() {
		var self = this;
		var hist = (self.lastMacSnap && self.lastMacSnap.history) || {};
		var today = resolveSafeTodayYmd(hist);
		var dates = Array.isArray(hist.dates) ? hist.dates : [];
		var earliest = dates.length ? dates[0] : today;
		var latest = dates.length ? dates[dates.length - 1] : today;

		var startIn = E('input', {
			'class': 'cbi-input-text zsqm-date-in',
			'type': 'date',
			'value': (self.histRangeMode !== 'today' && self.histStart) ? self.histStart : earliest
		});
		var endIn = E('input', {
			'class': 'cbi-input-text zsqm-date-in',
			'type': 'date',
			'value': (self.histRangeMode !== 'today' && self.histEnd) ? self.histEnd : latest
		});

		var histErrEl = E('div', { 'class': 'alert-message warning', 'style': 'display:none;' });

		var doPurge = function(args) {
			histErrEl.style.display = 'none';
			return fs.exec('/usr/sbin/sqm-npu-ctl', self.withSession(args)).then(function(res) {
				if (res && res.code !== 0)
					throw new Error((res.stderr || res.stdout || '').trim() || ('exit ' + res.code));
				var info = {};
				try { info = JSON.parse(res.stdout || '{}'); } catch (e) {}
				ui.hideModal();
				ui.addTimeLimitedNotification(null, E('p', {},
					_('cleared') + ' ' + (Number(info.deleted_files) || 0) + ' ' + _('days of history, freeing') + ' ' +
					fmtBytes(info.freed_bytes || 0) +
					(info.cleared_live ? _(', and cleared today\'s memory stats.') : _('。'))), 3500, 'notice');
				return self.fetchPanelData();
			}).catch(function(err) {
				histErrEl.textContent = _('Date cleanup failed:') + (err && err.message ? err.message : String(err));
				histErrEl.style.display = '';
			});
		};

		ui.showModal(_('Clean client behavior history manually by date'), [
			E('div', { 'class': 'zsqm-modal-body' }, [
				histErrEl,
				E('div', { 'class': 'zsqm-muted' },
					dates.length
						? (_('Existing archive on flash:') + earliest + ' ' + _('and') + ' ' + latest + ' ' + _('(total') + ' ' + dates.length + ' ' + _('days, using') + ' ' + fmtBytes(hist.storage_bytes || 0) + _('）。'))
						: _('No history archive files on flash; selecting a range that includes today clears today\'s live memory stats.')),
				E('div', { 'class': 'zsqm-btn-row' }, [
					E('span', { 'class': 'zsqm-text-sec', 'style': 'font-size:12.5px;font-weight:600;' }, _('Quick fill:')),
					E('button', {
						'type': 'button',
						'class': 'cbi-button zsqm-btn-sm',
						'click': function() {
							var cut = shiftYmd(today, -7);
							startIn.value = (earliest < cut) ? earliest : '2000-01-01';
							endIn.value = cut;
						}
					}, _('7 days ago')),
					E('button', {
						'type': 'button',
						'class': 'cbi-button zsqm-btn-sm',
						'click': function() {
							var cut = shiftYmd(today, -30);
							startIn.value = (earliest < cut) ? earliest : '2000-01-01';
							endIn.value = cut;
						}
					}, _('30 days ago')),
					E('button', {
						'type': 'button',
						'class': 'cbi-button zsqm-btn-sm',
						'click': function() {
							startIn.value = today;
							endIn.value = today;
						}
					}, _('Today only')),
					E('button', {
						'type': 'button',
						'class': 'cbi-button zsqm-btn-sm',
						'click': function() {
							startIn.value = earliest;
							endIn.value = latest;
						}
					}, _('All available dates'))
				]),
				E('div', { 'class': 'zsqm-form-grid-2' }, [
					E('label', { 'class': 'zsqm-field' }, [E('span', {}, _('Start date:')), startIn]),
					E('label', { 'class': 'zsqm-field' }, [E('span', {}, _('End date:')), endIn])
				]),
				E('div', { 'class': 'zsqm-muted' },
					_('Note: only daily archive files for the selected start/end dates (inclusive) are deleted; if the range covers today, today\'s memory stats are cleared too. History outside the range is unaffected.'))
			]),
			E('div', { 'class': 'zsqm-modal-foot button-row right' }, [
				E('button', { 'type': 'button', 'class': 'btn cbi-button', 'click': ui.hideModal }, _('Cancel')),
				E('button', {
					'type': 'button',
					'class': 'btn cbi-button cbi-button-reset',
					'click': function() { return doPurge(['hist-clear', 'all']); }
				}, _('Clear All History')),
				E('button', {
					'type': 'button',
					'class': 'btn cbi-button',
					'click': function() {
						var sv = String(startIn.value || '').trim();
						if (!/^\d{4}-\d{2}-\d{2}$/.test(sv)) {
							histErrEl.textContent = _('Enter a valid start date to delete archives strictly older than that date.');
							histErrEl.style.display = '';
							return;
						}
						histErrEl.style.display = 'none';
						return doPurge(['hist-clear', 'before', sv]);
					}
				}, _('Clean Before Start Date')),
				E('button', {
					'type': 'button',
					'class': 'btn cbi-button cbi-button-remove',
					'click': function() {
						var sv = String(startIn.value || '').trim();
						var ev = String(endIn.value || '').trim();
						if (!/^\d{4}-\d{2}-\d{2}$/.test(sv) || !/^\d{4}-\d{2}-\d{2}$/.test(ev) || sv > ev) {
							histErrEl.textContent = _('Enter a valid date range (start must not be after end).');
							histErrEl.style.display = '';
							return;
						}
						histErrEl.style.display = 'none';
						return doPurge(['hist-clear', sv, ev]);
					}
				}, _('Clean Selected Range'))
			])
		], 'cbi-modal', 'zsqm-modal');
	},

	openAppLimitModal: function(opts, onCancel) {
		var self = this;
		opts = opts || {};
		var ms = self.lastMacSnap || {};
		var st = self.lastStatus || {};
		var clients = Array.isArray(ms.clients) ? ms.clients : [];
		var alims = Array.isArray(ms.app_limits) ? ms.app_limits : (Array.isArray(st.app_limits) ? st.app_limits : []);

		/* Collect known apps from behavior portrait + app_hits so user can also pick from dropdown when adding manually */
		var knownApps = {};
		clients.forEach(function(cl) {
			(cl.apps || []).forEach(function(ap) {
				if (Number(ap.app_id) > 0) {
					knownApps[ap.app_id] = {
						app_id: Number(ap.app_id),
						cat_id: Number(ap.cat_id) || 0,
						name: l10nLabel(cleanAppLabel(ap.app_name || ap.label))
					};
				}
			});
		});
		(st.app_hits || []).forEach(function(ah) {
			if (Number(ah.app_id) > 0 && !knownApps[ah.app_id]) {
				knownApps[ah.app_id] = {
					app_id: Number(ah.app_id),
					cat_id: Number(ah.cat_id) || 0,
					name: cleanAppLabel(ah.name)
				};
			}
		});
		if (Number(opts.app_id) > 0 && !knownApps[opts.app_id]) {
			knownApps[opts.app_id] = {
				app_id: Number(opts.app_id),
				cat_id: Number(opts.cat_id) || 0,
				name: cleanAppLabel(opts.name || (_('App#') + opts.app_id))
			};
		}

		var initTargetVal = Number(opts.app_id) > 0
			? ('app:' + opts.app_id)
			: (Number(opts.cat_id) > 0 ? ('cat:' + opts.cat_id) : '');

		var targetSel = E('select', { 'class': 'cbi-input-select' }, [
			E('option', { 'value': '' }, _('— Select an identified app or category to limit —'))
		]);
		var catGroup = E('optgroup', { 'label': _('Limit by 12 categories') });
		ALL_CAT_DEFS.forEach(function(cd) {
			var v = 'cat:' + cd.id;
			catGroup.appendChild(E('option', { 'value': v, 'selected': initTargetVal === v ? '' : null },
				[_('category ·') + ' ' + cd.name + _('(whole category shares one hardware bucket)')]));
		});
		targetSel.appendChild(catGroup);

		var appArr = Object.keys(knownApps).map(function(k) { return knownApps[k]; })
			.sort(function(a, b) { return a.cat_id - b.cat_id || a.app_id - b.app_id; });
		if (appArr.length) {
			var appGroup = E('optgroup', { 'label': _('Rate limit by identified sub-application') });
			appArr.forEach(function(ap) {
				var v = 'app:' + ap.app_id;
				appGroup.appendChild(E('option', { 'value': v, 'selected': initTargetVal === v ? '' : null },
					[ap.name + ' (ID:' + ap.app_id + ')']));
			});
			targetSel.appendChild(appGroup);
		}

		var initMac = (opts.mac && opts.mac !== 'all' && opts.mac !== 'ALL') ? String(opts.mac).toLowerCase() : 'any';
		var scopeSel = E('select', { 'class': 'cbi-input-select' }, [
			E('option', { 'value': 'any', 'selected': initMac === 'any' ? '' : null }, _('Apply network-wide (all LAN clients share this app\'s hardware bucket)'))
		]);
		var seenMac = {};
		if (initMac !== 'any') {
			seenMac[initMac] = true;
			scopeSel.appendChild(E('option', { 'value': initMac, 'selected': '' },
				[_('Only selected clients:') + (opts.hostname ? (opts.hostname + ' · ') : '') + initMac]));
		}
		clients.forEach(function(cl) {
			var m = String(cl.mac || '').toLowerCase();
			if (!m || seenMac[m]) return;
			seenMac[m] = true;
			scopeSel.appendChild(E('option', { 'value': m },
				[_('Selected clients only:') + (cl.hostname || cl.ip || m) + ' (' + m + ')']));
		});

		var findExistingLim = function(tVal, mVal) {
			for (var i = 0; i < alims.length; i++) {
				var al = alims[i];
				var alMac = al.mac ? String(al.mac).toLowerCase() : 'any';
				var alTgt = Number(al.app_id) > 0 ? ('app:' + al.app_id) : ('cat:' + al.cat_id);
				if (alTgt === tVal && alMac === mVal)
					return al;
			}
			return null;
		};

		var curLim = findExistingLim(initTargetVal, initMac);
		var upIn = E('input', {
			'class': 'cbi-input-text', 'type': 'number', 'min': '0', 'max': '2500000',
			'value': String(curLim ? (curLim.up_kbps || 0) : (opts.up_kbps || 1024))
		});
		var dnIn = E('input', {
			'class': 'cbi-input-text', 'type': 'number', 'min': '0', 'max': '2500000',
			'value': String(curLim ? (curLim.down_kbps || 0) : (opts.down_kbps || 4096))
		});

		var presetRow = E('div', { 'class': 'zsqm-btn-row', 'style': 'margin-top:6px;' }, [
			['512K / 2M', 512, 2048],
			['1M / 4M', 1024, 4096],
			['2M / 10M', 2048, 10240],
			['5M / 20M', 5120, 20480],
			['10M / 50M', 10240, 51200]
		].map(function(p) {
			return E('button', {
				'type': 'button', 'class': 'cbi-button zsqm-btn-sm',
				'click': function() { upIn.value = String(p[1]); dnIn.value = String(p[2]); }
			}, p[0]);
		}));

		var appLimErrEl = E('div', { 'class': 'alert-message warning', 'style': 'display:none;' });

		var footerBtns = [
			E('button', {
				'type': 'button',
				'class': 'btn cbi-button',
				'click': function() {
					if (typeof onCancel === 'function')
						onCancel();
					else
						ui.hideModal();
				}
			}, _('Cancel'))
		];
		if (curLim) {
			footerBtns.push(E('button', {
				'type': 'button',
				'class': 'btn cbi-button cbi-button-remove',
				'click': function() {
					var tv = targetSel.value || initTargetVal;
					var mv = scopeSel.value || 'any';
					ui.hideModal();
					return self.runCtlAndRefresh(['app-limit', 'del', tv, mv], _('Removed the NPU hardware limit for this app/category.'));
				}
			}, _('Remove Limit')));
		}
		footerBtns.push(E('button', {
			'type': 'button',
			'class': 'btn cbi-button cbi-button-save',
			'click': function() {
				var tv = String(targetSel.value || '').trim();
				if (!tv) {
					appLimErrEl.textContent = _('Select an app or category to limit first.');
					appLimErrEl.style.display = '';
					return;
				}
				appLimErrEl.style.display = 'none';
				var mv = scopeSel.value || 'any';
				var uk = Math.max(0, parseInt(upIn.value, 10) || 0);
				var dk = Math.max(0, parseInt(dnIn.value, 10) || 0);
				var labelText = opts.name ? cleanAppLabel(opts.name) : '';
				if (!labelText && tv.indexOf('app:') === 0) {
					var ka = knownApps[parseInt(tv.slice(4), 10)];
					if (ka) labelText = ka.name;
				} else if (!labelText && tv.indexOf('cat:') === 0) {
					var cid = parseInt(tv.slice(4), 10);
					var cd = ALL_CAT_DEFS.find(function(x) { return x.id === cid; });
					if (cd) labelText = cd.name;
				}
				ui.hideModal();
				if (uk === 0 && dk === 0)
					return self.runCtlAndRefresh(['app-limit', 'del', tv, mv], _('Removed limit on "') + (labelText || tv) + _('".'));
				var args = ['app-limit', 'set', tv, mv, String(uk), String(dk)];
				if (labelText) args.push(labelText);
				return self.runCtlAndRefresh(args, _('Applied NPU PLCR-4K hardware limit to "') + (labelText || tv) + _('" (↑') + uk + ' / ↓' + dk + ' kbps）。',
					{ kind: 'app', key: tv, mac: mv });
			}
		}, _('Save & Apply Hardware Limit')));

		ui.showModal(_('NPU L7 App / Category Hardware Limit (PLCR-4K)'), [
			E('div', { 'class': 'zsqm-modal-body' }, [
				appLimErrEl,
				E('div', { 'class': 'zsqm-muted' },
					_('Binds matched app or category flows directly to the ZX279133 PLCR-4K dual hardware token buckets, rate-limiting in the ZCAM/DDR fast path with zero CPU cost and no impact on other traffic (0 = unlimited in that direction).')),
				E('label', { 'class': 'zsqm-field' }, [E('span', {}, _('Limit target (app or category):')), targetSel]),
				E('label', { 'class': 'zsqm-field' }, [E('span', {}, _('Client scope:')), scopeSel]),
				E('div', { 'class': 'zsqm-form-grid-2' }, [
					E('label', { 'class': 'zsqm-field' }, [E('span', {}, _('Uplink limit (kbit/s):')), upIn]),
					E('label', { 'class': 'zsqm-field' }, [E('span', {}, _('Downlink limit (kbit/s):')), dnIn])
				]),
				E('div', {}, [E('span', { 'class': 'zsqm-muted' }, _('Common presets:')), presetRow])
			]),
			E('div', { 'class': 'zsqm-modal-foot button-row right' }, footerBtns)
		], 'cbi-modal', 'zsqm-modal');
	},

	/* 点击“实时 OAF 规则识别命中排行”中合并后的应用：查看每终端用量明细。
	 * mode: 'merge'  = mac-snap clients[].apps[]（有终端维度）
	 *       'legacy' = status.app_hits 降级（仅全局命中，无终端维度）
	 * 安全：应用名/分类名/主机名/IP/MAC 等后端字符串一律经 appRankTextNode()
	 * 生成显式文本节点，不拼接 HTML、不依赖 E() 对字符串子节点的渲染方式。 */
	openAppUsageModal: function(item, mode) {
		var self = this;
		if (!item)
			return;

		var merged = (mode === 'merge');
		var title = appRankTitle(item);
		var catName = appRankCatName(item.catId, item.catName);
		var queueText = appRankQueueText(item.queues);
		var rows = merged ? appRankDetailRows(item) : [];
		var totalHits = Number(item.totalHits) || 0;
		var totalBytes = Number(item.totalBytes) || 0;
		var totalSec = Number(item.totalActiveSec) || 0;
		var txt = appRankTextNode;

		var summaryField = function(lbl, val) {
			return E('div', { 'style': 'display:flex;flex-direction:column;gap:2px;min-width:0;' }, [
				E('span', { 'class': 'zsqm-muted', 'style': 'font-size:11.5px;' }, txt(lbl)),
				E('strong', { 'style': 'color:var(--zsqm-text);font-variant-numeric:tabular-nums;word-break:break-word;' }, txt(val))
			]);
		};

		var summaryKids = [
			summaryField(_('App'), title),
			summaryField(_('Category'), catName),
			summaryField(_('Queue'), queueText),
			summaryField(_('Total hits'), fmtCompactNum(totalHits) + ' ' + _('flows'))
		];
		if (merged) {
			summaryKids.push(summaryField(_('Clients'), rows.length + ' ' + _('devices')));
			summaryKids.push(summaryField(_('Total traffic'), fmtBytes(totalBytes)));
			summaryKids.push(summaryField(_('Total active time'), fmtDuration(totalSec)));
		}

		var bodyKids = [
			E('div', {
				'class': 'zsqm-subpanel',
				'style': 'display:grid;grid-template-columns:repeat(auto-fit,minmax(140px,1fr));gap:8px 14px;'
			}, summaryKids)
		];

		if (merged && rows.length) {
			var bodyRows = rows.map(function(cl) {
				var mainName = String(cl.hostname || '').trim() ||
					String(cl.ip || '').trim() ||
					String(cl.mac || '').trim() ||
					_('Unknown client');
				var subBits = [];
				if (cl.ip && cl.ip !== mainName)
					subBits.push(String(cl.ip));
				if (cl.mac)
					subBits.push(String(cl.mac));
				var pct = totalBytes > 0
					? (((Number(cl.bytes) || 0) * 100) / totalBytes).toFixed(1) + '%'
					: '—';
				return E('tr', {}, [
					E('td', { 'style': 'word-break:break-word;' }, [
						E('div', { 'style': 'font-weight:600;' }, txt(mainName)),
						subBits.length
							? E('div', { 'class': 'zsqm-muted', 'style': 'font-size:11.5px;word-break:break-all;' },
								txt(subBits.join(' · ')))
							: null
					].filter(function(x) { return x != null; })),
					E('td', {}, E('span', { 'class': 'zsqm-tag zsqm-tag-info' },
						txt(appRankQueueText(cl.queues)))),
					E('td', { 'style': 'font-variant-numeric:tabular-nums;white-space:nowrap;' },
						txt(fmtCompactNum(cl.hits) + ' ' + _('flows'))),
					E('td', { 'class': 'zsqm-text-teal', 'style': 'font-weight:700;font-variant-numeric:tabular-nums;white-space:nowrap;' },
						txt(fmtDuration(cl.activeSec))),
					E('td', { 'style': 'font-weight:700;font-variant-numeric:tabular-nums;white-space:nowrap;' },
						txt(fmtBytes(cl.bytes))),
					E('td', { 'class': 'zsqm-muted', 'style': 'text-align:right;font-variant-numeric:tabular-nums;white-space:nowrap;' },
						txt(pct))
				]);
			});

			var footRow = E('tr', { 'style': 'font-weight:700;' }, [
				E('td', {}, txt(_('Total (') + rows.length + ' ' + _('clients)'))),
				E('td', {}, txt(queueText)),
				E('td', {}, txt(fmtCompactNum(totalHits) + ' ' + _('flows'))),
				E('td', { 'class': 'zsqm-text-teal' }, txt(fmtDuration(totalSec))),
				E('td', {}, txt(fmtBytes(totalBytes))),
				E('td', { 'style': 'text-align:right;' }, txt('100%'))
			]);

			bodyKids.push(E('div', { 'class': 'zsqm-table-wrap' }, [
				E('table', { 'class': 'zsqm-table' }, [
					E('thead', {}, E('tr', {}, [
						E('th', {}, _('Client (hostname / IP / MAC)')),
						E('th', {}, _('Queue')),
						E('th', {}, _('Flows')),
						E('th', {}, _('Active time')),
						E('th', {}, _('Traffic')),
						E('th', { 'style': 'text-align:right;' }, _('Share'))
					])),
					E('tbody', {}, bodyRows),
					E('tfoot', {}, footRow)
				])
			]));
		} else if (merged) {
			bodyKids.push(E('div', { 'class': 'zsqm-muted' },
				txt(_('No per-client details available for this app (mac-snap returned no client app stats); refresh and try again later.'))));
		} else {
			bodyKids.push(E('div', { 'class': 'zsqm-muted', 'style': 'line-height:1.6;' }, [
				txt(_('Currently showing device-wide global hit statistics,')),
				txt(_('which lacks per-client dimensions; per-client details will be used automatically once mac-snap client app stats are available.'))
			]));
		}

		bodyKids.push(E('div', { 'class': 'zsqm-muted', 'style': 'font-size:11.5px;line-height:1.6;' },
			txt(merged
				? _('Details: mac-snap clients[].apps[] merged across clients per app; flows = hits, active time = sum of per-client active time, traffic = sum of bytes, sorted by traffic descending.')
				: _('Device-side global hits are merged per app (multiple rule hits for the same app are summed).'))));

		var footerBtns = [
			E('button', { 'type': 'button', 'class': 'btn cbi-button', 'click': ui.hideModal }, _('Close'))
		];
		if (Number(item.appId) > 0) {
			footerBtns.push(E('button', {
				'type': 'button',
				'class': 'btn cbi-button cbi-button-action',
				'click': function() {
					self.openAppLimitModal({
						app_id: Number(item.appId),
						cat_id: Number(item.catId) || 0,
						name: item.appName || title,
						mac: 'any'
					}, function() {
						self.openAppUsageModal(item, mode);
					});
				}
			}, _('Set NPU hardware limit for this app')));
		}

		ui.showModal(
			String(title || '') + ' ' + _('— per-client usage breakdown'),
			[
				E('div', { 'class': 'zsqm-modal-body' }, bodyKids),
				E('div', { 'class': 'zsqm-modal-foot button-row right' }, footerBtns)
			],
			'cbi-modal', 'zsqm-modal', 'zsqm-modal-wide'
		);
	},

	openCategoryAppsModal: function(catId, catName, activeClient) {
		var self = this;
		var ms = self.lastMacSnap || {};
		var alims = Array.isArray(ms.app_limits) ? ms.app_limits : [];
		var cid = Number(catId) || 0;
		var cname = cleanAppLabel(catName || (cid === 0 ? _('Other traffic') : (_('Category #') + cid)));
		var isSingleMac = activeClient && activeClient.mac && activeClient.mac !== 'ALL';
		var srcList = isSingleMac ? [activeClient] : (Array.isArray(ms.clients) ? ms.clients : []);

		var appAgg = {};
		var totalCatBytes = 0;
		srcList.forEach(function(cl) {
			(cl.apps || []).forEach(function(ap) {
				if (Number(ap.cat_id || 0) !== cid) return;
				var anm = l10nLabel(cleanAppLabel(ap.app_name || ap.label));
				var key = String(ap.app_id || 0) + ':' + anm;
				if (!appAgg[key]) {
					appAgg[key] = {
						app_id: Number(ap.app_id) || 0,
						cat_id: cid,
						name: anm,
						queue: ap.queue !== undefined ? Number(ap.queue) : 4,
						active_sec: 0,
						bytes: 0,
						hits: 0
					};
				}
				appAgg[key].bytes += Number(ap.bytes) || 0;
				appAgg[key].active_sec = Math.max(appAgg[key].active_sec, Number(ap.active_sec) || 0);
				appAgg[key].hits += Number(ap.hits) || 0;
				totalCatBytes += Number(ap.bytes) || 0;
			});
		});

		var apps = Object.keys(appAgg).map(function(k) { return appAgg[k]; })
			.sort(function(a, b) { return b.bytes - a.bytes; });
		var totalCatSec = 0;
		apps.forEach(function(a) { totalCatSec += a.active_sec; });

		var findAppLim = function(aid) {
			for (var i = 0; i < alims.length; i++) {
				var al = alims[i];
				if (Number(al.app_id) !== Number(aid)) continue;
				if (!al.mac) return al;
				if (isSingleMac && String(al.mac).toLowerCase() === String(activeClient.mac).toLowerCase())
					return al;
			}
			return null;
		};

		var scopeTitle = isSingleMac
			? ((activeClient.hostname || activeClient.ip || activeClient.mac) + ' (' + activeClient.mac + ')')
			: _('All active clients summary');

		var rows = apps.length ? apps.map(function(it) {
			var pct = totalCatBytes > 0 ? ((it.bytes * 100) / totalCatBytes).toFixed(1) + '%' : '0.0%';
			var lim = it.app_id > 0 ? findAppLim(it.app_id) : null;
			return E('tr', {}, [
				E('td', { 'style': 'word-break:break-word;' }, [
					E('strong', {}, [it.name]),
					' ',
					E('span', { 'class': 'zsqm-tag zsqm-tag-info' }, 'Q' + it.queue),
					lim ? E('span', { 'class': 'zsqm-tag zsqm-tag-warn', 'style': 'margin-left:4px;' },
						_('Limited ↓') + lim.down_kbps + 'k') : ''
				]),
				E('td', { 'class': 'zsqm-text-teal', 'style': 'font-weight:700;font-variant-numeric:tabular-nums;white-space:nowrap;' }, fmtDuration(it.active_sec)),
				E('td', { 'style': 'font-weight:700;font-variant-numeric:tabular-nums;white-space:nowrap;' }, fmtBytes(it.bytes)),
				E('td', { 'class': 'zsqm-muted', 'style': 'font-variant-numeric:tabular-nums;white-space:nowrap;' }, pct + ' · ' + fmtCompactNum(it.hits) + ' ' + _('flows')),
				E('td', { 'style': 'text-align:right;' }, it.app_id > 0 ? E('div', { 'style': 'display:flex;flex-wrap:wrap;justify-content:flex-end;gap:4px;' }, [
					E('button', {
						'type': 'button',
						'class': 'cbi-button cbi-button-action zsqm-btn-sm',
						'click': function() {
							self.openAppLimitModal({
								app_id: it.app_id,
								cat_id: cid,
								name: it.name,
								mac: isSingleMac ? activeClient.mac : 'any',
								hostname: isSingleMac ? (activeClient.hostname || activeClient.ip) : ''
							}, function() {
								self.openCategoryAppsModal(catId, catName, activeClient);
							});
						}
					}, lim ? _('Adjust Limit') : _('App Limit')),
					E('button', {
						'type': 'button',
						'class': 'cbi-button zsqm-btn-sm',
						'click': function() {
							self.openMacPolicyModal(
								isSingleMac ? activeClient.mac : '',
								isSingleMac ? (activeClient.hostname || activeClient.ip) : '',
								null,
								{ app_id: it.app_id, app_name: it.name, cat_id: cid },
								function() {
									self.openCategoryAppsModal(catId, catName, activeClient);
								}
							);
						}
					}, _('Add to Schedule/Quota Control'))
				]) : E('span', { 'class': 'zsqm-muted' }, _('Unspecified')))
			]);
		}) : [
			E('tr', {}, [
				E('td', { 'colspan': '5', 'class': 'zsqm-muted', 'style': 'text-align:center;padding:18px;' },
					[_('No identified app traffic in the current range under "') + cname + _('".')])
			])
		];

		ui.showModal(E('span', {}, [ cname + ' ' + _('— active time and traffic breakdown by application in this category') ]), [
			E('div', { 'class': 'zsqm-modal-body' }, [
				E('div', { 'class': 'zsqm-subpanel', 'style': 'display:flex;justify-content:space-between;align-items:center;flex-wrap:wrap;gap:8px;' }, [
					E('div', { 'class': 'zsqm-text-sec', 'style': 'font-size:12.5px;' }, [
						E('strong', { 'style': 'color:var(--zsqm-text);' }, [scopeTitle]),
						' ' + _('· identified applications') + ' ', E('strong', { 'style': 'color:var(--zsqm-text);' }, String(apps.length)), ' ' + _('apps'),
						' ' + _('· total active time') + ' ', E('strong', { 'class': 'zsqm-text-teal' }, fmtDuration(totalCatSec)),
						' ' + _('· cumulative traffic') + ' ', E('strong', { 'style': 'color:var(--zsqm-text);' }, fmtBytes(totalCatBytes))
					]),
					(cid >= 1 && cid <= 12) ? E('div', { 'class': 'zsqm-btn-row' }, [
						E('button', {
							'type': 'button', 'class': 'cbi-button cbi-button-action zsqm-btn-sm',
							'click': function() {
								self.openAppLimitModal({
									cat_id: cid,
									name: cname,
									mac: isSingleMac ? activeClient.mac : 'any',
									hostname: isSingleMac ? (activeClient.hostname || activeClient.ip) : ''
								}, function() {
									self.openCategoryAppsModal(catId, catName, activeClient);
								});
							}
						}, _('Limit Whole Category')),
						E('button', {
							'type': 'button', 'class': 'cbi-button cbi-button-apply zsqm-btn-sm',
							'click': function() {
								self.openMacPolicyModal(
									isSingleMac ? activeClient.mac : '',
									isSingleMac ? (activeClient.hostname || activeClient.ip) : '',
									null,
									{ cat_id: cid },
									function() {
										self.openCategoryAppsModal(catId, catName, activeClient);
									}
								);
							}
						}, _('Category Schedule/Quota Control'))
					]) : ''
				]),
				E('div', { 'class': 'zsqm-table-wrap' }, [
					E('table', { 'class': 'zsqm-table' }, [
						E('thead', {}, E('tr', {}, [
							E('th', {}, _('App / Hardware Queue')),
							E('th', {}, _('Active Time')),
							E('th', {}, _('Traffic')),
							E('th', {}, _('Share / Hits')),
							E('th', { 'style': 'text-align:right;' }, _('Control actions'))
						])),
						E('tbody', {}, rows)
					])
				])
			]),
			E('div', { 'class': 'zsqm-modal-foot button-row right' }, [
				E('button', { 'type': 'button', 'class': 'btn cbi-button', 'click': ui.hideModal }, _('Close'))
			])
		], 'cbi-modal', 'zsqm-modal', 'zsqm-modal-wide');
	},

	openMacPolicyModal: function(prefillMac, prefillName, existingSid, prefillL7, onCancel) {
		var self = this;
		prefillL7 = prefillL7 || {};
		var ms = self.lastMacSnap || { clients: [] };
		var clients = Array.isArray(ms.clients) ? ms.clients : [];

		var readUciTokenStr = function(sid, key) {
			var v = uci.get('sqm-npu', sid, key);
			if (Array.isArray(v)) return v.join(',');
			return v ? String(v) : '';
		};

		var rawTq = existingSid ? uci.get('sqm-npu', existingSid, 'target_queue') : null;
		var cur = existingSid ? {
			name: uci.get('sqm-npu', existingSid, 'name') || '',
			mac: uci.get('sqm-npu', existingSid, 'mac') || '',
			mode: uci.get('sqm-npu', existingSid, 'mode') || 'block',
			target_queue: (rawTq != null && rawTq !== '') ? String(rawTq) : '1',
			weekdays: uci.get('sqm-npu', existingSid, 'weekdays') || 'all',
			start_time: uci.get('sqm-npu', existingSid, 'start_time') || '00:00',
			end_time: uci.get('sqm-npu', existingSid, 'end_time') || '24:00',
			up_kbps: uci.get('sqm-npu', existingSid, 'up_kbps') || '512',
			down_kbps: uci.get('sqm-npu', existingSid, 'down_kbps') || '2048',
			cats: readUciTokenStr(existingSid, 'cats'),
			apps: readUciTokenStr(existingSid, 'apps'),
			quota_min: uci.get('sqm-npu', existingSid, 'quota_min') || '0',
			quota_mb: uci.get('sqm-npu', existingSid, 'quota_mb') || '0',
			quic_fallback: uci.get('sqm-npu', existingSid, 'quic_fallback'),
			block_doh: uci.get('sqm-npu', existingSid, 'block_doh') === '1',
			enabled: uci.get('sqm-npu', existingSid, 'enabled') !== '0'
		} : {
			name: prefillName || '',
			mac: prefillMac || (clients[0] ? clients[0].mac : ''),
			mode: prefillL7.mode || 'block',
			target_queue: '1',
			weekdays: 'all',
			start_time: (prefillL7.app_id || prefillL7.cat_id) ? '00:00' : '23:00',
			end_time: (prefillL7.app_id || prefillL7.cat_id) ? '24:00' : '07:00',
			up_kbps: '512',
			down_kbps: '2048',
			cats: (prefillL7.cat_id && !prefillL7.app_id) ? String(prefillL7.cat_id) : '',
			apps: prefillL7.app_id ? String(prefillL7.app_id) : '',
			quota_min: '0',
			quota_mb: '0',
			quic_fallback: null,
			block_doh: false,
			enabled: true
		};

		/* Build candidate app dictionary from portrait clients + live rules + app_hits + app_limits + prefill */
		var appDict = {};
		clients.forEach(function(cl) {
			(cl.apps || []).forEach(function(ap) {
				if (Number(ap.app_id) > 0) {
					var aid = Number(ap.app_id);
					if (!appDict[aid]) {
						appDict[aid] = {
							id: aid,
							cat_id: Number(ap.cat_id) || 0,
							name: l10nLabel(cleanAppLabel(ap.app_name || ap.label)),
							bytes: 0
						};
					}
					appDict[aid].bytes += Number(ap.bytes) || 0;
				}
			});
		});
		(ms.rules || []).forEach(function(r) {
			(r.apps || []).forEach(function(a) {
				if (Number(a.id) > 0 && !appDict[a.id])
					appDict[a.id] = { id: Number(a.id), cat_id: Number(a.cat_id) || 0, name: cleanAppLabel(a.name), bytes: 0 };
			});
		});
		((self.lastStatus && self.lastStatus.app_hits) || []).forEach(function(ah) {
			var aid = Number(ah.app_id);
			if (aid > 0 && !appDict[aid])
				appDict[aid] = { id: aid, cat_id: Number(ah.cat_id) || 0, name: cleanAppLabel(ah.name || ah.app_name || (_('App#') + aid)), bytes: 0 };
		});
		(ms.app_limits || (self.lastStatus && self.lastStatus.app_limits) || []).forEach(function(al) {
			var aid = Number(al.app_id);
			if (aid > 0 && !appDict[aid])
				appDict[aid] = { id: aid, cat_id: Number(al.cat_id) || 0, name: cleanAppLabel(al.app_name || al.label || (_('App#') + aid)), bytes: 0 };
		});
		if (Number(prefillL7.app_id) > 0 && !appDict[prefillL7.app_id]) {
			appDict[prefillL7.app_id] = {
				id: Number(prefillL7.app_id),
				cat_id: Number(prefillL7.cat_id) || 0,
				name: cleanAppLabel(prefillL7.app_name || (_('App#') + prefillL7.app_id)),
				bytes: 1
			};
		}

		var nameIn = E('input', { 'class': 'cbi-input-text', 'type': 'text', 'value': cur.name, 'placeholder': _('e.g. Kids tablet / Living room TV / Office PC') });
		var macIn = E('input', { 'class': 'cbi-input-text', 'type': 'text', 'value': cur.mac, 'placeholder': 'aa:bb:cc:dd:ee:ff' });
		var devPick = E('select', {
			'class': 'cbi-input-select',
			'change': function(ev) {
				var v = ev.target.value;
				if (!v) return;
				var found = clients.find(function(c) { return c.mac === v; });
				macIn.value = v;
				if (found && !nameIn.value.trim())
					nameIn.value = found.hostname || found.ip || v;
			}
		}, [E('option', { 'value': '' }, _('— Quick select from online clients —'))].concat(clients.map(function(c) {
			return E('option', {
				'value': c.mac,
				'selected': (cur.mac && String(cur.mac).toLowerCase() === String(c.mac).toLowerCase()) ? '' : null
			}, [(c.hostname || c.ip || _('clients')) + ' (' + c.mac + ')']);
		})));

		var parsedTq = parseInt(cur.target_queue, 10);
		if (isNaN(parsedTq) || parsedTq < 0 || parsedTq > 7) parsedTq = 1;
		var initModeVal = String(cur.mode || 'block').toLowerCase();
		if (initModeVal === 'drop') initModeVal = 'block';
		else if (initModeVal === 'throttle') initModeVal = 'low';
		else if (initModeVal === 'priority') initModeVal = 'vip';
		else if (initModeVal === 'queue') initModeVal = 'q' + parsedTq;

		var lowWrap = E('div', { 'class': 'zsqm-form-grid-2', 'style': 'display:' + (initModeVal === 'low' ? 'grid' : 'none') + ';margin-top:8px;' });
		var upIn = E('input', { 'class': 'cbi-input-text', 'type': 'number', 'min': '64', 'value': cur.up_kbps });
		var downIn = E('input', { 'class': 'cbi-input-text', 'type': 'number', 'min': '64', 'value': cur.down_kbps });
		lowWrap.appendChild(E('label', { 'class': 'zsqm-field' }, [E('span', {}, _('Uplink limit (kbit/s, ≥64):')), upIn]));
		lowWrap.appendChild(E('label', { 'class': 'zsqm-field' }, [E('span', {}, _('Downlink limit (kbit/s, ≥64):')), downIn]));

		var modeSel = E('select', {
			'class': 'cbi-input-select',
			'change': function(ev) {
				lowWrap.style.display = (ev.target.value === 'low') ? 'grid' : 'none';
			}
		}, [
			E('option', { 'value': 'block', 'selected': initModeVal === 'block' ? '' : null }, _('Application blocking (TCP RST fast reset + removal of unloaded NPU hardware flows)')),
			E('option', { 'value': 'low',   'selected': initModeVal === 'low'   ? '' : null }, _('NPU hardware limit (bind selected app/category or whole device to a PLCR-4K token bucket)')),
			E('option', { 'value': 'vip',   'selected': initModeVal === 'vip'   ? '' : null }, _('VIP priority (Q1 low-latency high-weight queue + P2P penalty exemption)')),
			E('option', { 'value': 'q0',    'selected': initModeVal === 'q0'    ? '' : null }, _('Pin to hardware queue Q0 (top-priority control / VoIP)')),
			E('option', { 'value': 'q1',    'selected': initModeVal === 'q1'    ? '' : null }, _('Pin to hardware queue Q1 (gaming / video calls)')),
			E('option', { 'value': 'q2',    'selected': initModeVal === 'q2'    ? '' : null }, _('Pin to hardware queue Q2 (social / live streaming)')),
			E('option', { 'value': 'q3',    'selected': initModeVal === 'q3'    ? '' : null }, _('Pin to hardware queue Q3 (live video / priority web)')),
			E('option', { 'value': 'q4',    'selected': initModeVal === 'q4'    ? '' : null }, _('Pin to hardware queue Q4 (video & audio / general)')),
			E('option', { 'value': 'q5',    'selected': initModeVal === 'q5'    ? '' : null }, _('Pin to hardware queue Q5 (video buffer flows)')),
			E('option', { 'value': 'q6',    'selected': initModeVal === 'q6'    ? '' : null }, _('Pin to hardware queue Q6 (background downloads)')),
			E('option', { 'value': 'q7',    'selected': initModeVal === 'q7'    ? '' : null }, _('Pin to hardware queue Q7 (lowest-priority background)'))
		]);

		var selCats = {};
		cur.cats.split(/[\s,]+/).forEach(function(x) { var n = parseInt(x, 10); if (n >= 1 && n <= 12) selCats[n] = true; });
		var selApps = {};
		cur.apps.split(/[\s,]+/).forEach(function(x) {
			var n = parseInt(x, 10);
			if (n > 0) {
				selApps[n] = true;
				if (!appDict[n])
					appDict[n] = { id: n, cat_id: 0, name: _('App#') + n, bytes: 0 };
			}
		});

		var hasInitScope = Object.keys(selCats).length > 0 || Object.keys(selApps).length > 0;
		var defaultQuic = cur.quic_fallback != null ? (cur.quic_fallback !== '0') : hasInitScope;
		var quicTouched = (cur.quic_fallback != null);
		var catChecks = {};
		var appChecks = {};
		var quicCb = E('input', {
			'type': 'checkbox',
			'checked': defaultQuic ? 'checked' : null,
			'change': function() { quicTouched = true; }
		});
		var syncDefaultQuic = function() {
			if (quicTouched) return;
			var hasScope = Object.keys(catChecks).some(function(k) { return catChecks[k].checked; }) ||
			               Object.keys(appChecks).some(function(k) { return appChecks[k].checked; });
			quicCb.checked = hasScope;
		};

		var catGrid = E('div', { 'style': 'display:flex;flex-wrap:wrap;gap:6px;margin-top:4px;' }, ALL_CAT_DEFS.map(function(cd) {
			var cb = E('input', { 'type': 'checkbox', 'checked': selCats[cd.id] ? 'checked' : null, 'change': syncDefaultQuic });
			catChecks[cd.id] = cb;
			return E('label', { 'class': 'zsqm-chip-cat' }, [
				cb,
				E('span', { 'style': 'width:7px;height:7px;border-radius:50%;flex-shrink:0;background:' + cd.color + ';' }),
				cd.name
			]);
		}));

		var appList = Object.keys(appDict).map(function(k) { return appDict[k]; })
			.sort(function(a, b) {
				var sa = selApps[a.id] ? 1 : 0, sb = selApps[b.id] ? 1 : 0;
				return (sb - sa) || (b.bytes - a.bytes) || (a.id - b.id);
			});
		var appGrid = appList.length ? E('div', { 'style': 'display:flex;flex-wrap:wrap;gap:6px;margin-top:4px;' }, appList.map(function(ap) {
			var cb = E('input', { 'type': 'checkbox', 'checked': selApps[ap.id] ? 'checked' : null, 'change': syncDefaultQuic });
			appChecks[ap.id] = cb;
			return E('label', { 'class': 'zsqm-chip-app' }, [
				cb, ap.name
			]);
		})) : E('div', { 'class': 'zsqm-muted', 'style': 'margin-top:4px;' },
			_('No specific app records yet. Select one of the 12 categories above, or import from the Client Behavior category dialog once traffic appears.'));

		var qMinIn = E('input', { 'class': 'cbi-input-text', 'type': 'number', 'min': '0', 'value': cur.quota_min, 'placeholder': _('0 = effective immediately in the slot') });
		var qMbIn = E('input', { 'class': 'cbi-input-text', 'type': 'number', 'min': '0', 'value': cur.quota_mb, 'placeholder': _('0 = unlimited') });

		var dohCb = E('input', { 'type': 'checkbox', 'checked': cur.block_doh ? 'checked' : null });

		var isAllDay = (cur.start_time === '00:00' && (cur.end_time === '24:00' || cur.end_time === '00:00'));
		var initStart = isAllDay ? '00:00' : (cur.start_time === '24:00' ? '00:00' : cur.start_time);
		var initEnd = isAllDay ? '23:59' : (cur.end_time === '24:00' ? '23:59' : cur.end_time);
		var startIn = E('input', { 'class': 'cbi-input-text', 'type': 'time', 'value': initStart, 'disabled': isAllDay ? 'disabled' : null, 'style': 'width:128px;max-width:100%;' });
		var endIn = E('input', { 'class': 'cbi-input-text', 'type': 'time', 'value': initEnd, 'disabled': isAllDay ? 'disabled' : null, 'style': 'width:128px;max-width:100%;' });
		var allDayCb = E('input', {
			'type': 'checkbox',
			'checked': isAllDay ? 'checked' : null,
			'change': function(ev) {
				var on = !!ev.target.checked;
				startIn.disabled = on;
				endIn.disabled = on;
			}
		});

		var initDays = {};
		var wRaw = String(cur.weekdays || 'all').trim().toLowerCase();
		if (wRaw === 'all' || wRaw === '*') {
			WEEKDAY_ITEMS.forEach(function(w) { initDays[w.val] = true; });
		} else if (wRaw === 'weekdays') {
			['1', '2', '3', '4', '5'].forEach(function(k) { initDays[k] = true; });
		} else if (wRaw === 'weekend') {
			['0', '6'].forEach(function(k) { initDays[k] = true; });
		} else {
			wRaw.split(/[\s,]+/).forEach(function(k) {
				if (k === '7') k = '0';
				initDays[k] = true;
			});
		}

		var dayChecks = {};
		var dayRow = E('div', { 'style': 'display:flex;flex-wrap:wrap;gap:10px;margin-top:6px;' }, WEEKDAY_ITEMS.map(function(w) {
			var cb = E('input', { 'type': 'checkbox', 'checked': initDays[w.val] ? 'checked' : null });
			dayChecks[w.val] = cb;
			return E('label', { 'style': 'display:inline-flex;align-items:center;gap:4px;font-size:12.5px;' }, [cb, w.label]);
		}));

		var polErrEl = E('div', { 'class': 'alert-message warning', 'style': 'display:none;' });

		ui.showModal(existingSid ? _('Edit schedule & quota policy') : _('New schedule & quota policy'), [
			E('div', { 'class': 'zsqm-modal-body' }, [
				polErrEl,
				E('label', { 'class': 'zsqm-field' }, [E('span', {}, _('Quick select client from behavior profile:')), devPick]),
				E('div', { 'class': 'zsqm-form-grid-2' }, [
					E('label', { 'class': 'zsqm-field' }, [E('span', {}, _('Client label:')), nameIn]),
					E('label', { 'class': 'zsqm-field' }, [E('span', {}, _('Client MAC address:')), macIn])
				]),
				E('div', {}, [
					E('label', { 'class': 'zsqm-field' }, [E('span', {}, _('Action (synced with NPU flow table and PLCR-4K):')), modeSel]),
					lowWrap
				]),
				E('div', { 'class': 'zsqm-subpanel' }, [
					E('div', { 'style': 'font-weight:700;font-size:12.5px;color:var(--zsqm-text);margin-bottom:4px;' },
						_('Scope (all empty = control the whole device; checked categories/apps = limit only the selected traffic, leaving other usage untouched)')),
					E('div', { 'class': 'zsqm-muted' }, _('Select by 12 categories:')),
					catGrid,
					E('div', { 'class': 'zsqm-muted', 'style': 'margin-top:8px;' }, _('Select specific identified apps (up to 8):')),
					appGrid
				]),
				E('div', { 'class': 'zsqm-form-grid-2' }, [
					E('label', { 'class': 'zsqm-field' }, [E('span', {}, _('Daily time quota (minutes, 0 = effective on schedule entry):')), qMinIn]),
					E('label', { 'class': 'zsqm-field' }, [E('span', {}, _('Daily traffic quota (MB, 0 = effective on schedule entry):')), qMbIn])
				]),
				E('div', {}, [
					E('div', { 'style': 'display:flex;justify-content:space-between;align-items:center;flex-wrap:wrap;gap:6px;' }, [
						E('span', { 'class': 'zsqm-text-sec', 'style': 'font-size:12.5px;' }, _('Active days:')),
						E('span', { 'style': 'display:flex;gap:8px;font-size:12px;' }, [
							E('a', { 'href': '#', 'click': function(e) { e.preventDefault(); WEEKDAY_ITEMS.forEach(function(w) { dayChecks[w.val].checked = true; }); } }, _('Daily')),
							E('a', { 'href': '#', 'click': function(e) { e.preventDefault(); WEEKDAY_ITEMS.forEach(function(w) { dayChecks[w.val].checked = ['1','2','3','4','5'].indexOf(w.val) >= 0; }); } }, _('Weekdays')),
							E('a', { 'href': '#', 'click': function(e) { e.preventDefault(); WEEKDAY_ITEMS.forEach(function(w) { dayChecks[w.val].checked = ['0','6'].indexOf(w.val) >= 0; }); } }, _('Weekends'))
						])
					]),
					dayRow
				]),
				E('div', { 'style': 'display:flex;flex-wrap:wrap;align-items:center;gap:8px;font-size:12.5px;' }, [
					E('span', { 'class': 'zsqm-text-sec' }, _('Active hours (overnight supported, e.g. 23:00 to 07:00):')),
					startIn, E('span', {}, _('to')), endIn,
					E('label', { 'style': 'display:inline-flex;align-items:center;gap:4px;font-size:12.5px;' }, [
						allDayCb, _('All day (00:00–24:00)')
					])
				]),
				E('div', { 'class': 'zsqm-callout-warn' }, [
					E('label', { 'style': 'display:inline-flex;align-items:center;gap:5px;cursor:pointer;' }, [
						quicCb, _('Anti-QUIC evasion (block UDP:443 to force TCP TLS SNI identification)')
					]),
					E('label', { 'style': 'display:inline-flex;align-items:center;gap:5px;cursor:pointer;' }, [
						dohCb, _('Anti-DoH/DoT & proxy evasion (block encrypted DNS :853 and proxy tunnels)')
					])
				])
			]),
			E('div', { 'class': 'zsqm-modal-foot button-row right' }, [
				E('button', {
					'type': 'button',
					'class': 'btn cbi-button',
					'click': function() {
						if (typeof onCancel === 'function')
							onCancel();
						else
							ui.hideModal();
					}
				}, _('Cancel')),
				E('button', {
					'type': 'button',
					'class': 'btn cbi-button cbi-button-save',
					'click': function() {
						var mac = String(macIn.value || '').trim().toLowerCase();
						if (!/^([0-9a-f]{2}:){5}[0-9a-f]{2}$/.test(mac) ||
						    mac === '00:00:00:00:00:00' ||
						    (parseInt(mac.slice(0, 2), 16) & 1) !== 0) {
							polErrEl.textContent = _('Enter a valid unicast client MAC address (e.g. aa:bb:cc:dd:ee:ff).');
							polErrEl.style.display = '';
							return;
						}
						var picked = [];
						WEEKDAY_ITEMS.forEach(function(w) {
							if (dayChecks[w.val].checked) picked.push(w.val);
						});
						if (!picked.length) {
							polErrEl.textContent = _('Select at least one active day.');
							polErrEl.style.display = '';
							return;
						}
						polErrEl.style.display = 'none';
						var pickedCats = [];
						Object.keys(catChecks).forEach(function(cid) {
							if (catChecks[cid].checked) pickedCats.push(cid);
						});
						var pickedApps = [];
						appList.forEach(function(ap) {
							if (appChecks[ap.id] && appChecks[ap.id].checked && pickedApps.length < 8)
								pickedApps.push(String(ap.id));
						});

						var mv = modeSel.value;
						var uciMode = mv, uciTq = '1';
						if (/^q[0-7]$/.test(mv)) {
							uciMode = 'queue';
							uciTq = mv.slice(1);
						}

						var wVal = (picked.length === 7) ? 'all' : picked.join(',');
						var stVal = allDayCb.checked ? '00:00' : (startIn.value || '00:00');
						var enVal = allDayCb.checked ? '24:00' : (endIn.value || '23:59');
						var sid = existingSid || uci.add('sqm-npu', 'mac_policy');
						uci.set('sqm-npu', sid, 'enabled', cur.enabled ? '1' : '0');
						uci.set('sqm-npu', sid, 'name', String(nameIn.value || '').trim() || mac);
						uci.set('sqm-npu', sid, 'mac', mac);
						uci.set('sqm-npu', sid, 'mode', uciMode);
						uci.set('sqm-npu', sid, 'target_queue', uciTq);
						uci.set('sqm-npu', sid, 'weekdays', wVal);
						uci.set('sqm-npu', sid, 'start_time', stVal);
						uci.set('sqm-npu', sid, 'end_time', enVal);
						if (uciMode === 'low') {
							uci.set('sqm-npu', sid, 'up_kbps', String(Math.max(64, parseInt(upIn.value, 10) || 512)));
							uci.set('sqm-npu', sid, 'down_kbps', String(Math.max(64, parseInt(downIn.value, 10) || 2048)));
						}
						if (pickedCats.length) uci.set('sqm-npu', sid, 'cats', pickedCats.join(','));
						else uci.unset('sqm-npu', sid, 'cats');
						if (pickedApps.length) uci.set('sqm-npu', sid, 'apps', pickedApps.join(','));
						else uci.unset('sqm-npu', sid, 'apps');

						var qMin = Math.max(0, parseInt(qMinIn.value, 10) || 0);
						var qMb = Math.max(0, parseInt(qMbIn.value, 10) || 0);
						if (qMin > 0) uci.set('sqm-npu', sid, 'quota_min', String(qMin));
						else uci.unset('sqm-npu', sid, 'quota_min');
						if (qMb > 0) uci.set('sqm-npu', sid, 'quota_mb', String(qMb));
						else uci.unset('sqm-npu', sid, 'quota_mb');

						uci.set('sqm-npu', sid, 'quic_fallback', quicCb.checked ? '1' : '0');
						uci.set('sqm-npu', sid, 'block_doh', dohCb.checked ? '1' : '0');

						var verify = cur.enabled ? self.policyVerifyOpts({
							mode: uciMode, cats: pickedCats, apps: pickedApps, quota_min: qMin, quota_mb: qMb
						}) : null;

						ui.hideModal();
						return self.commitSqmUci().then(function() {
							return self.runCtlAndRefresh(['apply'], _('Saved and synced to NPU L7 policy and firewall sets.'), verify);
						}).catch(function(err) {
							ui.addNotification(null, E('p', {}, [_('Failed to save control policy:') + (err && err.message ? err.message : String(err))]), 'danger');
						});
					}
				}, _('Save & Apply'))
			])
		], 'cbi-modal', 'zsqm-modal', 'zsqm-modal-wide');
	},

	/* While SQM is off sqm-npu-ctl applies only the rules that block a whole device */
	policyNeedsSqm: function(sec) {
		return uci.get('sqm-npu', 'wan', 'enabled') !== '1' &&
			((sec.mode || 'block') !== 'block' ||
			 String(sec.cats || '') !== '' || String(sec.apps || '') !== '' ||
			 Number(sec.quota_min) > 0 || Number(sec.quota_mb) > 0);
	},

	policyVerifyOpts: function(sec) {
		return this.policyNeedsSqm(sec) ? {
			needsSqm: true,
			notFoundMsg: _('SQM is off. Without SQM only a rule that blocks a whole device works; rate limits, queues, quotas and rules for single applications or categories start to work when SQM is enabled.')
		} : null;
	},

	renderSchedulePanel: function() {
		var self = this;
		var ms = self.lastMacSnap || { clients: [], rules: [], app_limits: [], audit: [] };
		var st = self.lastStatus || {};
		var clients = Array.isArray(ms.clients) ? ms.clients : [];
		var liveRules = Array.isArray(ms.rules) ? ms.rules : [];
		var appLimits = Array.isArray(ms.app_limits) ? ms.app_limits : (Array.isArray(st.app_limits) ? st.app_limits : []);
		var audits = Array.isArray(ms.audit) ? ms.audit : [];
		var sections = uci.sections('sqm-npu', 'mac_policy') || [];

		var clientByMac = {};
		clients.forEach(function(c) {
			if (c && c.mac) clientByMac[String(c.mac).toLowerCase()] = c;
		});

		/* Build app name resolver from portrait + live rules */
		var appNameMap = {};
		clients.forEach(function(c) {
			(c.apps || []).forEach(function(a) {
				if (Number(a.app_id) > 0)
					appNameMap[a.app_id] = cleanAppLabel(a.app_name || a.label);
			});
		});
		liveRules.forEach(function(r) {
			(r.apps || []).forEach(function(a) {
				if (Number(a.id) > 0)
					appNameMap[a.id] = cleanAppLabel(a.name);
			});
		});
		var catNameMap = {};
		ALL_CAT_DEFS.forEach(function(cd) { catNameMap[cd.id] = cd.name; });

		/* Match UCI sections with live kernel rule telemetry (quota usage, active status, resolved app names) */
		var findLiveRule = function(sec) {
			var sid = sec['.name'];
			var byId = liveRules.find(function(r) { return r.uci_id && r.uci_id === sid; });
			if (byId) return byId;
			var m = String(sec.mac || '').toLowerCase();
			return liveRules.find(function(r) {
				return String(r.mac || '').toLowerCase() === m &&
				       (r.start || '00:00') === (sec.start_time || '00:00');
			}) || null;
		};

		/* Group policies + per-MAC app_limits by client MAC */
		var macMap = {};
		var ensureGroup = function(macRaw, fallbackName) {
			var m = String(macRaw || '').toLowerCase();
			if (!m) return null;
			if (!macMap[m]) {
				var cl = clientByMac[m] || null;
				macMap[m] = {
					mac: m,
					client: cl,
					title: (cl && (cl.hostname || cl.ip)) || fallbackName || m,
					ip: cl ? (cl.ip || '') : '',
					secs: [],
					limits: []
				};
			}
			return macMap[m];
		};

		sections.forEach(function(sec) {
			var g = ensureGroup(sec.mac, sec.name);
			if (g) g.secs.push(sec);
		});
		appLimits.forEach(function(al) {
			if (al.mac) {
				var g = ensureGroup(al.mac, '');
				if (g) g.limits.push(al);
			}
		});

		var renderModeBadge = function(sec) {
			var m = sec.mode || 'block';
			var tq = (sec.target_queue != null && sec.target_queue !== '') ? sec.target_queue : 1;
			if (m === 'block')
				return E('span', { 'class': 'zsqm-badge zsqm-b-blk' }, _('Application blocking'));
			if (m === 'low')
				return E('span', { 'class': 'zsqm-badge zsqm-b-low' }, [_('HW limit ↑') + (sec.up_kbps || 512) + '/↓' + (sec.down_kbps || 2048) + 'k']);
			if (m === 'queue')
				return E('span', { 'class': 'zsqm-badge zsqm-b-vip' }, [_('Pin queue Q') + tq]);
			return E('span', { 'class': 'zsqm-badge zsqm-b-vip' }, _('VIP priority'));
		};

		var parseScopeTags = function(sec, lr) {
			var tags = [];
			var catIds = [];
			var rawCats = Array.isArray(sec.cats) ? sec.cats.join(',') : String(sec.cats || '');
			rawCats.split(/[\s,]+/).forEach(function(x) {
				var n = parseInt(x, 10);
				if (n >= 1 && n <= 12 && catIds.indexOf(n) < 0) catIds.push(n);
			});
			catIds.forEach(function(cid) {
				tags.push(E('span', { 'class': 'zsqm-tag zsqm-tag-purple' },
					[_('category ·') + ' ' + (catNameMap[cid] || ('#' + cid))]));
			});

			var appIds = [];
			var rawApps = Array.isArray(sec.apps) ? sec.apps.join(',') : String(sec.apps || '');
			rawApps.split(/[\s,]+/).forEach(function(x) {
				var n = parseInt(x, 10);
				if (n > 0 && appIds.indexOf(n) < 0) appIds.push(n);
			});
			appIds.forEach(function(aid) {
				var anm = appNameMap[aid];
				if (!anm && lr && Array.isArray(lr.apps)) {
					var fa = lr.apps.find(function(x) { return Number(x.id) === aid; });
					if (fa) anm = cleanAppLabel(fa.name);
				}
				tags.push(E('span', { 'class': 'zsqm-tag zsqm-tag-info' },
					[_('application ·') + ' ' + (anm || ('#' + aid))]));
			});

			if (!tags.length) {
				tags.push(E('span', { 'class': 'zsqm-tag zsqm-tag-neutral' }, _('Whole-device traffic')));
			}
			if (sec.quic_fallback !== '0' && (catIds.length || appIds.length || sec.quic_fallback === '1')) {
				tags.push(E('span', { 'class': 'zsqm-tag zsqm-tag-warn' }, _('QUIC fallback')));
			}
			if (sec.block_doh === '1') {
				tags.push(E('span', { 'class': 'zsqm-tag zsqm-tag-err' }, _('Anti-DoH/proxy')));
			}
			return tags;
		};

		var macKeys = Object.keys(macMap);
		var unmanagedClients = clients.filter(function(c) {
			return c && c.mac && !macMap[String(c.mac).toLowerCase()];
		});


		var labelFn = function(catName, appName) {
			var c = catName ? l10nName(catName) : '';
			var a = appName ? l10nLabel(cleanAppLabel(appName)) : '';
			if (c && a && c !== a) return c + ' · ' + a;
			return a || c || _('Other');
		};
		return E('div', { 'class': 'zsqm-schedule-panel', 'style': 'display:flex;flex-direction:column;gap:14px;' }, [
			this.renderControlOverview({
				clients: clients,
				sections: sections,
				appLimits: appLimits,
				audits: audits,
				unmanagedClients: unmanagedClients,
				st: st,
				findLiveRule: findLiveRule
			}),
			/* Main Client-Centric L7 Policy Card */
			E('div', { 'class': 'zsqm-card' }, [
				E('div', { 'class': 'zsqm-sec-hd' }, [
					E('div', {}, [
						E('div', { 'class': 'zsqm-sec-title' }, _('Client schedule & quota policies')),
						E('div', { 'class': 'zsqm-muted' },
							_('Supports per-MAC blocking, hardware rate limiting or queue pinning to a given application out of the 12 categories')),
						uci.get('sqm-npu', 'wan', 'enabled') !== '1' ? E('div', { 'class': 'zsqm-callout-warn' },
							_('SQM is off. Without SQM only a rule that blocks a whole device works; rate limits, queues, quotas and rules for single applications or categories start to work when SQM is enabled.')) : ''
					]),
					E('div', { 'class': 'zsqm-btn-row' }, [
						E('button', {
							'type': 'button',
							'class': 'cbi-button cbi-button-add',
							'click': function() { self.openMacPolicyModal('', ''); }
						}, _('+ New control policy')),
						E('button', {
							'type': 'button',
							'class': 'cbi-button cbi-button-action',
							'click': function() { self.openAppLimitModal({}); }
						}, _('+ Add App Hardware Limit')),
						E('button', {
							'type': 'button',
							'class': 'cbi-button cbi-button-apply',
							'click': function() {
								return self.runCtlAndRefresh(['sync-mac-policy', '--force'], _('Re-synced all client L7 schedules, quotas and evasion policies.'));
							}
						}, _('Re-sync Now'))
					])
				]),

				/* Quick cards for online unmanaged clients */
				this.renderUnmanagedQuickCards(unmanagedClients, function(raw) {
					return l10nLabel(cleanAppLabel(raw));
				}),

				macKeys.length ? E('div', { 'class': 'zsqm-ctl-grid' }, macKeys.map(function(m) {
					var grp = macMap[m];
					var cl = grp.client;
					var grpActive = 0;
					grp.secs.forEach(function(sec) {
						if (sec.enabled !== '0') {
							var glr = findLiveRule(sec);
							if (glr && glr.active) grpActive++;
						}
					});
					return E('div', { 'class': 'zsqm-ctl-card', 'data-policy-mac': grp.mac }, [
						E('div', { 'class': 'zsqm-policy-metrics' }, [
							E('span', { 'class': 'zsqm-policy-pill ' + (grpActive > 0 ? 'is-on' : '') },
								[ _('Active %s/%s').format(String(grpActive), String(grp.secs.length)) ]),
							grp.limits.length ? E('span', { 'class': 'zsqm-policy-pill is-limit' },
								[ _('%s app limits').format(String(grp.limits.length)) ]) : '',
							cl ? E('span', { 'class': 'zsqm-policy-pill' },
								[ _('Today %s').format(fmtBytes((Number(cl.rx_bytes) || 0) + (Number(cl.tx_bytes) || 0))) ]) : ''
						].filter(Boolean)),
						E('div', { 'style': 'display:flex;justify-content:space-between;align-items:flex-start;gap:8px;flex-wrap:wrap;' }, [
							E('div', { 'style': 'min-width:0;' }, [
								E('div', { 'style': 'display:flex;align-items:center;gap:6px;flex-wrap:wrap;' }, [
									E('strong', { 'style': 'font-size:14px;color:var(--zsqm-text);' }, [grp.title]),
									cl ? E('span', { 'class': 'zsqm-tag zsqm-tag-ok' }, _('Online')) : E('span', { 'class': 'zsqm-tag zsqm-tag-neutral' }, _('Offline / standby')),
									(cl && cl.is_pcdn) ? E('span', { 'class': 'zsqm-badge zsqm-b-blk' }, _('Abnormal PCDN upload')) : '',
									(cl && cl.quota_hit) ? E('span', { 'class': 'zsqm-badge zsqm-b-low' }, _('Quota hit')) : ''
								]),
								E('div', { 'class': 'zsqm-muted', 'style': 'margin-top:2px;' },
									[ grp.mac + (grp.ip ? (' · IP ' + grp.ip) : '') ])
							]),
							E('div', { 'style': 'display:flex;gap:4px;flex-wrap:wrap;' }, [
								cl ? E('button', {
									'type': 'button', 'class': 'cbi-button zsqm-btn-sm',
									'click': function() {
										self.selectedMac = cl.mac;
										self.activePanel = 'behavior';
										self.refreshActiveView();
									}
								}, _('Behavior')) : '',
								E('button', {
									'type': 'button', 'class': 'cbi-button cbi-button-action zsqm-btn-sm',
									'click': function() { self.openMacPolicyModal(grp.mac, grp.title); }
								}, _('+ Add Rule'))
							])
						]),

						/* Per-MAC independent L7 PLCR rate limits */
						grp.limits.length ? E('div', { 'style': 'display:flex;flex-wrap:wrap;gap:6px;' }, grp.limits.map(function(al) {
							return E('span', {
								'class': 'zsqm-tag zsqm-tag-teal',
								'style': 'cursor:pointer;',
								'title': _('Click to adjust or remove this device\'s app hardware limit'),
								'click': function() {
									self.openAppLimitModal({ app_id: al.app_id, cat_id: al.cat_id, name: al.app_name, mac: al.mac });
								}
							}, [_('per-device limit ·') + ' ' + l10nLabel(cleanAppLabel(al.app_name || al.label)) + ' ↑' + al.up_kbps + '/↓' + al.down_kbps + 'k (' + (al.flows || 0) + _('flows)')]);
						})) : '',

						/* Scheduled / Quota L7 rules for this MAC */
						E('div', { 'style': 'display:flex;flex-direction:column;gap:8px;' }, grp.secs.map(function(sec) {
							var sid = sec['.name'];
							var en = sec.enabled !== '0';
							var lr = findLiveRule(sec);
							var activeNow = en && lr && !!lr.active;
							var qMin = Number(sec.quota_min || (lr && lr.quota_min) || 0);
							var qMb = Number(sec.quota_mb || (lr && lr.quota_mb) || 0);
							var usedSec = lr ? (Number(lr.used_sec) || 0) : 0;
							var usedMb = lr ? (Number(lr.used_mb) || 0) : 0;
							var qPct = 0;
							if (qMin > 0) qPct = Math.max(qPct, Math.min(100, (usedSec * 100) / (qMin * 60)));
							if (qMb > 0)  qPct = Math.max(qPct, Math.min(100, (usedMb * 100) / qMb));

							return E('div', { 'class': 'zsqm-subpanel' }, [
								E('div', { 'style': 'display:flex;justify-content:space-between;align-items:center;gap:6px;flex-wrap:wrap;' }, [
									E('div', { 'style': 'display:flex;align-items:center;gap:6px;flex-wrap:wrap;' }, [
										E('input', {
											'type': 'checkbox',
											'checked': en ? 'checked' : null,
											'title': _('Enable/disable this policy'),
											'change': function(ev) {
												uci.set('sqm-npu', sid, 'enabled', ev.target.checked ? '1' : '0');
												self.commitSqmUci().then(function() {
													return self.runCtlAndRefresh(['apply'], _('Policy toggle updated and synced to kernel and firewall.'),
														ev.target.checked ? self.policyVerifyOpts(sec) : null);
												}).catch(function(err) {
													ui.addNotification(null, E('p', {}, [_('Failed to update policy toggle:') + (err && err.message ? err.message : String(err))]), 'danger');
												});
											}
										}),
										renderModeBadge(sec),
										E('span', { 'class': 'zsqm-text-sec', 'style': 'font-size:12px;' },
											[weekdaysStrText(sec.weekdays) + ' ' + (sec.start_time || '00:00') + '–' + (sec.end_time || '24:00')]),
										!en
											? E('span', { 'class': 'zsqm-muted' }, _('Disabled'))
											: self.policyNeedsSqm(sec)
											? E('span', { 'class': 'zsqm-text-err', 'style': 'font-size:11.5px;font-weight:600;' }, _('Not active: SQM is off'))
											: (activeNow
												? E('span', { 'class': 'zsqm-text-sec', 'style': 'font-size:11.5px;font-weight:700;' }, _('Active'))
												: ((qMin > 0 || qMb > 0)
													? E('span', { 'class': 'zsqm-text-sec', 'style': 'font-size:11.5px;font-weight:600;' }, _('Quota tracking'))
													: E('span', { 'class': 'zsqm-muted' }, _('Outside schedule'))))
									]),
									E('div', { 'style': 'display:flex;gap:4px;' }, [
										E('button', {
											'type': 'button', 'class': 'cbi-button zsqm-btn-sm',
											'click': function() { self.openMacPolicyModal(sec.mac, sec.name, sid); }
										}, _('Edit')),
										E('button', {
											'type': 'button', 'class': 'cbi-button cbi-button-remove zsqm-btn-sm',
											'click': function() {
												var delErrEl = E('div', { 'class': 'alert-message danger', 'style': 'display:none;' });
												var cBtn = E('button', { 'type': 'button', 'class': 'btn cbi-button cbi-button-neutral', 'click': ui.hideModal }, _('Cancel'));
												var dBtn = E('button', {
													'type': 'button',
													'class': 'btn cbi-button cbi-button-remove',
													'click': function() {
														delErrEl.style.display = 'none';
														cBtn.disabled = true;
														dBtn.disabled = true;
														dBtn.classList.add('spinning');
														uci.remove('sqm-npu', sid);
														self.commitSqmUci().then(function() {
															ui.hideModal();
															return self.runCtlAndRefresh(['apply'], _('Control policy deleted.'));
														}).catch(function(err) {
															cBtn.disabled = false;
															dBtn.disabled = false;
															dBtn.classList.remove('spinning');
															delErrEl.textContent = _('Failed to delete control policy:') + (err && err.message ? err.message : String(err));
															delErrEl.style.display = '';
														});
													}
												}, _('Confirm Delete'));
												ui.showModal(_('Confirm Delete Control Policy'), [
													E('div', { 'class': 'zsqm-modal-body' }, [
														delErrEl,
														E('p', {}, [ _('Delete scheduled control policy "') + (sec.name || sec.mac || sid) + _('"? NPU set rules will be re-synced immediately.') ])
													]),
													E('div', { 'class': 'zsqm-modal-foot button-row right' }, [ cBtn, dBtn ])
												], 'cbi-modal', 'zsqm-modal');
											}
										}, _('Delete'))
									])
								]),
								E('div', { 'style': 'display:flex;flex-wrap:wrap;gap:5px;margin-top:6px;' }, parseScopeTags(sec, lr)),
																self.renderQuotaProgress(qMin, qMb, usedSec, usedMb, !!(lr && lr.quota_hit))
							]);
						}))
					]);
				})) : self.renderPolicyEmptyState()
			]),

			/* Global & Per-MAC L7 App/Category Rate-Limits Card */
			this.renderL7LimitDashboard(appLimits, clientByMac, labelFn),

			/* Enterprise L7 DPI Hit & Anti-Evasion Audit Log Card */
			this.renderL7AuditCard(audits, labelFn)

		]);
	},

	renderRulesPanel: function(customTextRef) {
		var self = this;
		var st = self.lastStatus || {};
		var cfg = st.config || {};
		var dbInfo = describeOafDb(cfg);
		var dbPresent = dbInfo.present;
		var uciEnabled = uci.get('sqm-npu', 'wan', 'enabled') === '1';
		var uciBalanced = String(uci.get('sqm-npu', 'wan', 'profile') || cfg.profile || 'smart') === 'balanced';

		var clearLegacyOafKeys = function() {
			var dirty = false;
			if (uci.get('sqm-npu', 'wan', 'oaf_mode') != null) {
				uci.unset('sqm-npu', 'wan', 'oaf_mode');
				dirty = true;
			}
			if (uci.get('sqm-npu', 'wan', 'enable_oaf_sigs') != null) {
				uci.unset('sqm-npu', 'wan', 'enable_oaf_sigs');
				dirty = true;
			}
			return dirty;
		};

		var ta = E('textarea', {
			'class': 'zsqm-textarea',
			'spellcheck': 'false',
			'placeholder': _('# Zero-built-in-rules architecture: queues are split only when shaping is active, smart priority is selected and at least 1 OAF rule is loaded\n# App IDs 1–49999 are open for custom rules:\n#class Gaming @game\n101 Custom LAN server:[udp;;8211;;;] @game\ndomain bilivideo.com q2 Video & audio·Bilibili fast lane')
		});
		ta.value = customTextRef.value || '';

		ta.addEventListener('input', function() {
			customTextRef.value = ta.value;
			customTextRef.dirty = true;
		});

		var fileInput = E('input', {
			'type': 'file',
			'accept': '.cfg,.conf,.txt',
			'style': 'display:none;'
		});
		var importMode = 'replace';
		fileInput.addEventListener('change', function(ev) {
			var file = ev.target.files && ev.target.files[0];
			if (!file) return;
			var reader = new FileReader();
			reader.onload = function(loadEv) {
				var content = String(loadEv.target.result || '');
				if (importMode === 'append' && ta.value.trim())
					ta.value = ta.value.replace(/\s*$/, '\n\n') + content;
				else
					ta.value = content;
				customTextRef.value = ta.value;
				ui.addTimeLimitedNotification(null, E('p', {},
					[_('Loaded rules from file "') + file.name + _('" (') + (importMode === 'append' ? _('append') : _('replace')) + _('); click "Save & Hot-Reload Rules" to apply.')]), 3500, 'notice');
				fileInput.value = '';
			};
			reader.readAsText(file, 'UTF-8');
		});

		var insertSnippet = function(snippet) {
			ta.value = (ta.value.trim() ? (ta.value.replace(/\s*$/, '\n') + snippet + '\n') : (snippet + '\n'));
			customTextRef.value = ta.value;
		};

		var dbUploadToast = !uciEnabled
			? _('oaf.db passed ZOAF validation and was installed to /etc/sqm-npu/oaf.db (SQM is disabled; enable it in Flow Overview → Basic Settings and save to activate the queue split).')
			: (uciBalanced
				? _('oaf.db passed ZOAF validation and was installed to /etc/sqm-npu/oaf.db (currently balanced pass-through; switch back to Smart Queue Priority to activate the Q0–Q7 split).')
				: _('oaf.db passed ZOAF validation and was atomically installed; hardware rules and the Q0–Q7 split are hot-synced.'));

		var cfgReloadToast = !uciEnabled
			? _('custom_oaf.cfg saved (SQM is disabled; enable it in Flow Overview → Basic Settings and save to activate the queue split).')
			: (uciBalanced
				? _('custom_oaf.cfg saved (currently balanced pass-through; switch back to Smart Queue Priority to activate the Q0–Q7 split).')
				: _('custom_oaf.cfg saved; hardware queue split and rule table synced.'));

		return E('div', { 'class': 'zsqm-card' }, [
			fileInput,
			E('div', { 'class': 'zsqm-db-card' }, [
				E('div', { 'class': 'zsqm-db-card-main' }, [
					E('div', { 'class': 'zsqm-db-icon-box ' + dbInfo.boxCls }, [
						dbIconSvg(20)
					]),
					E('div', { 'style': 'min-width:0;' }, [
						E('div', { 'style': 'display:flex;flex-wrap:wrap;align-items:center;gap:8px;margin-bottom:3px;' }, [
							E('span', { 'style': 'font-size:13.5px;font-weight:700;' }, _('External Compiled Rule Database (oaf.db)')),
							E('span', { 'class': 'zsqm-tag ' + dbInfo.tagCls }, dbInfo.tagText),
							E('code', { 'style': 'font-size:11.5px;opacity:0.8;' }, OAF_DB_PATH)
						]),
						E('div', { 'class': 'zsqm-muted' }, dbInfo.detailText)
					])
				]),
				E('div', { 'class': 'zsqm-btn-row' }, [
					E('button', {
						'type': 'button',
						'class': 'cbi-button cbi-button-action zsqm-btn-icon',
						'click': function(ev) {
							return ui.uploadFile(OAF_DB_STAGE_PATH, ev.target).then(function() {
								var needCommit = clearLegacyOafKeys();
								var curDb = uci.get('sqm-npu', 'wan', 'enable_oaf_db');
								if (curDb !== '1') {
									self.syncFormMapField('enable_oaf_db', '1', true);
									needCommit = true;
								}
								return needCommit ? self.commitSqmUci() : null;
							}).then(function() {
								return self.runCtlAndRefresh(['oaf-install', OAF_DB_STAGE_PATH], dbUploadToast);
							}).catch(function(err) {
								if (!isUploadCancelled(err))
									ui.addNotification(null, E('p', {}, [_('Failed to upload oaf.db:') + (err.message || String(err))]), 'danger');
							});
						}
					}, [dbIconSvg(13), E('span', {}, dbPresent ? _('Replace oaf.db') : _('Upload oaf.db'))]),
					dbPresent ? E('button', {
						'type': 'button',
						'class': 'cbi-button cbi-button-remove',
						'click': function() {
							var rmErrEl = E('div', { 'class': 'alert-message danger', 'style': 'display:none;' });
							var cBtn = E('button', { 'type': 'button', 'class': 'btn cbi-button cbi-button-neutral', 'click': ui.hideModal }, _('Cancel'));
							var rBtn = E('button', {
								'type': 'button',
								'class': 'btn cbi-button cbi-button-remove',
								'click': function() {
									rmErrEl.style.display = 'none';
									cBtn.disabled = true;
									rBtn.disabled = true;
									rBtn.classList.add('spinning');
									fs.remove(OAF_DB_PATH).then(function() {
										ui.hideModal();
										return self.runCtlAndRefresh(['oaf-reload'], _('External oaf.db removed; queue split state recalculated.'));
									}).catch(function(err) {
										cBtn.disabled = false;
										rBtn.disabled = false;
										rBtn.classList.remove('spinning');
										rmErrEl.textContent = _('Failed to remove oaf.db:') + (err && err.message ? err.message : String(err));
										rmErrEl.style.display = '';
									});
								}
							}, _('Confirm Remove'));
							ui.showModal(_('Confirm Remove External Rule Database (oaf.db)'), [
								E('div', { 'class': 'zsqm-modal-body' }, [
									rmErrEl,
									E('p', {}, _('confirm removal of the external application signature database') + ' ' + OAF_DB_PATH + ' ' + _('and reload the NPU L7 rules?'))
								]),
								E('div', { 'class': 'zsqm-modal-foot button-row right' }, [ cBtn, rBtn ])
							], 'cbi-modal', 'zsqm-modal');
						}
					}, _('Remove oaf.db')) : ''
				])
			]),
			E('div', { 'class': 'zsqm-sec-hd', 'style': 'margin-bottom:10px;' }, [
				E('div', {}, [
					E('div', { 'class': 'zsqm-sec-title' }, _('Custom Text Rules (/etc/sqm-npu/custom_oaf.cfg)')),
					E('div', { 'class': 'zsqm-muted' },
						_('Zero-builtin mode: the firmware ships no default application/port/protocol signatures. Currently loaded into the kernel:') + ' ' +
						(cfg.domain_rules || 0) + ' ' + _('domains +') + ' ' + (cfg.sig_rules || 0) + ' ' + _('L7 signatures (custom_oaf.cfg takes precedence over oaf.db).'))
				]),
				E('div', { 'class': 'zsqm-btn-row' }, [
					E('button', {
						'type': 'button',
						'class': 'cbi-button',
						'click': function() { importMode = 'replace'; fileInput.click(); }
					}, _('Import .cfg (Replace)')),
					E('button', {
						'type': 'button',
						'class': 'cbi-button',
						'click': function() { importMode = 'append'; fileInput.click(); }
					}, _('Import .cfg (Append)')),
					E('button', {
						'type': 'button',
						'class': 'cbi-button',
						'click': function() {
							var blob = new Blob([ta.value || ''], { type: 'text/plain;charset=utf-8' });
							var url = URL.createObjectURL(blob);
							var a = E('a', { 'href': url, 'download': 'custom_oaf.cfg' });
							document.body.appendChild(a);
							a.click();
							document.body.removeChild(a);
							URL.revokeObjectURL(url);
						}
					}, _('Export Backup .cfg')),
					E('button', {
						'type': 'button',
						'class': 'cbi-button cbi-button-save',
						'click': function() {
							var body = (ta.value || '').replace(/\r\n/g, '\n');
							if (body && !body.endsWith('\n')) body += '\n';
							return fs.write(CUSTOM_OAF_PATH, body).then(function() {
								var needCommit = clearLegacyOafKeys();
								if (uci.get('sqm-npu', 'wan', 'enable_custom_oaf') !== '1') {
									self.syncFormMapField('enable_custom_oaf', '1', true);
									needCommit = true;
								}
								return needCommit ? self.commitSqmUci() : null;
							}).then(function() {
								return self.runCtlAndRefresh(['oaf-reload'], cfgReloadToast);
							}).catch(function(err) {
								ui.addNotification(null, E('p', {}, [_('Failed to save or hot-reload rules:') + (err && err.message ? err.message : String(err))]), 'danger');
							});
						}
					}, _('Save & Hot-Reload OAF Rules'))
				])
			]),
			E('div', { 'class': 'zsqm-btn-row', 'style': 'margin-bottom:8px;' }, [
				E('span', { 'class': 'zsqm-muted' }, _('Quick-insert rule templates (IDs 1–49999 available):')),
				E('button', {
					'type': 'button',
					'class': 'cbi-button zsqm-btn-sm',
					'click': function() { insertSnippet(_('#class Gaming @game\n101 Private LAN match:[udp;;27015-27030;;;] @game')); }
				}, _('+ Gaming template')),
				E('button', {
					'type': 'button',
					'class': 'cbi-button zsqm-btn-sm',
					'click': function() { insertSnippet(_('#class Video & audio @q3\ndomain emby.local q3 Video & audio·Home cinema lane')); }
				}, _('+ Video & audio template')),
				E('button', {
					'type': 'button',
					'class': 'cbi-button zsqm-btn-sm',
					'click': function() { insertSnippet(_('#class P2P traffic @bt\n102 Private PCDN node:[tcp_udp;;58000-58500;;;] @bt')); }
				}, _('+ P2P shaping template'))
			]),
			ta
		]);
	},

	openFlowLimitModal: function(conn) {
		var self = this;
		var initScope = (conn.cap_scope === 'group') ? 'group' : 'flow';
		var scopeSel = E('select', { 'class': 'cbi-input-select' }, [
			E('option', { 'value': 'flow', 'selected': initScope === 'flow' ? '' : null }, _('Single Flow (5-Tuple Dedicated PLCR Bucket)')),
			E('option', { 'value': 'group', 'selected': initScope === 'group' ? '' : null }, _('Same-Port Service Group (Multi-Thread Shared PLCR Bucket)')),
			conn.lan_ip ? E('option', { 'value': 'mac' }, _('Whole LAN Device (Hardware MAC Policer 0x414/0x814)')) : ''
		]);
		var initUp = Number(conn.cap_up_kbps) || 0;
		var initDn = conn.cap_id ? (Number(conn.cap_down_kbps) || 0) : (Number(conn.cap_down_kbps) || 20000);
		var upIn = E('input', { 'class': 'cbi-input-text', 'type': 'number', 'min': '0', 'value': String(initUp) });
		var downIn = E('input', { 'class': 'cbi-input-text', 'type': 'number', 'min': '0', 'value': String(initDn) });

		var flowPresetRow = E('div', { 'class': 'zsqm-btn-row', 'style': 'margin-top:4px;' }, [
			[_('Unlimited / 10M'), 0, 10000],
			['2M / 20M', 2000, 20000],
			['5M / 50M', 5000, 50000],
			['10M / 100M', 10000, 100000]
		].map(function(p) {
			return E('button', {
				'type': 'button', 'class': 'cbi-button zsqm-btn-sm',
				'click': function() { upIn.value = String(p[1]); downIn.value = String(p[2]); }
			}, p[0]);
		}));

		ui.showModal(_('NPU Hardware Rate Limit (Zero CPU Steady-State)'), [
			E('div', { 'class': 'zsqm-modal-body' }, [
				E('div', { 'class': 'zsqm-muted', 'style': 'word-break:break-all;' },
					[ String(conn.proto || '').toUpperCase() + ' · ' + conn.lan_ip + ':' + conn.lan_port + ' → ' + conn.peer_ip + ':' + conn.peer_port ]),
				E('label', { 'class': 'zsqm-field' }, [E('span', {}, _('Hardware Policer Scope') + _('：')), scopeSel]),
				E('div', { 'class': 'zsqm-form-grid-2' }, [
					E('label', { 'class': 'zsqm-field' }, [E('span', {}, _('Upload Cap:') + ' ' + _('(kbit/s, 0 = unlimited)')), upIn]),
					E('label', { 'class': 'zsqm-field' }, [E('span', {}, _('Download Cap:') + ' ' + _('(kbit/s, 0 = unlimited)')), downIn])
				]),
				E('div', {}, [E('span', { 'class': 'zsqm-muted' }, _('Common presets:')), flowPresetRow])
			]),
			E('div', { 'class': 'zsqm-modal-foot button-row right' }, [
				E('button', { 'type': 'button', 'class': 'btn cbi-button', 'click': ui.hideModal }, _('Cancel')),
				E('button', {
					'type': 'button',
					'class': 'btn cbi-button cbi-button-apply',
					'click': function() {
						var up = Math.max(0, parseInt(upIn.value, 10) || 0);
						var dn = Math.max(0, parseInt(downIn.value, 10) || 0);
						ui.hideModal();
						if (scopeSel.value === 'mac' && conn.lan_ip) {
							return self.runCtlAndRefresh(['host-limit', 'set', conn.lan_ip, String(up), String(dn)],
						_('Whole-device hardware MAC limit applied.'),
						{ kind: 'host', key: conn.lan_ip, field: 'ip' });
						}
						var args = ['flow-limit', 'set', scopeSel.value, conn.proto,
							conn.lan_ip,
							scopeSel.value === 'flow' ? String(conn.lan_port) : '0',
							scopeSel.value === 'flow' ? conn.peer_ip : 'any',
							String(conn.peer_port), String(up), String(dn), '1800'];
						return self.runCtlAndRefresh(args, _('NPU PLCR token-bucket limit applied.'), {
							kind: 'flow',
							scope: scopeSel.value,
							proto: conn.proto,
							lan: conn.lan_ip,
							lport: scopeSel.value === 'flow' ? Number(conn.lan_port || 0) : 0,
							peer: scopeSel.value === 'flow' ? conn.peer_ip : 'any',
							pport: Number(conn.peer_port || 0)
						});
					}
				}, _('Apply Hardware Limit'))
			])
		], 'cbi-modal', 'zsqm-modal');
	},

	openHostLimitModal: function(prefillTarget, prefillUp, prefillDown) {
		var self = this;
		var ms = self.lastMacSnap || { clients: [] };
		var targetIn = E('input', {
			'class': 'cbi-input-text',
			'type': 'text',
			'value': prefillTarget || '',
			'placeholder': _('aa:bb:cc:dd:ee:ff or 192.168.x.x')
		});
		var devPick = E('select', {
			'class': 'cbi-input-select',
			'change': function(ev) {
				if (ev.target.value) targetIn.value = ev.target.value;
			}
		}, [E('option', { 'value': '' }, _('— Quick select from online clients —'))].concat((ms.clients || []).map(function(c) {
			return E('option', { 'value': c.mac }, [(c.hostname || c.ip || _('clients')) + ' (' + c.mac + ')']);
		})));
		var upIn = E('input', { 'class': 'cbi-input-text', 'type': 'number', 'min': '0', 'value': String(prefillUp !== undefined ? prefillUp : 0) });
		var downIn = E('input', { 'class': 'cbi-input-text', 'type': 'number', 'min': '0', 'value': String(prefillDown !== undefined ? prefillDown : 50000) });
		var hostPresetRow = E('div', { 'class': 'zsqm-btn-row', 'style': 'margin-top:4px;' }, [
			[_('Unlimited / 20M'), 0, 20000],
			['5M / 50M', 5000, 50000],
			['10M / 100M', 10000, 100000],
			['30M / 300M', 30000, 300000]
		].map(function(p) {
			return E('button', {
				'type': 'button', 'class': 'cbi-button zsqm-btn-sm',
				'click': function() { upIn.value = String(p[1]); downIn.value = String(p[2]); }
			}, p[0]);
		}));

		var hostLimErrEl = E('div', { 'class': 'alert-message warning', 'style': 'display:none;' });

		ui.showModal(_('Whole-device Hardware MAC Token Bucket (0x414/0x814)'), [
			E('div', { 'class': 'zsqm-modal-body' }, [
				hostLimErrEl,
				E('label', { 'class': 'zsqm-field' }, [E('span', {}, _('Quick select online device:')), devPick]),
				E('label', { 'class': 'zsqm-field' }, [E('span', {}, _('Target MAC or LAN IP:')), targetIn]),
				E('div', { 'class': 'zsqm-form-grid-2' }, [
					E('label', { 'class': 'zsqm-field' }, [E('span', {}, _('Uplink cap (kbit/s, 0 = unlimited):')), upIn]),
					E('label', { 'class': 'zsqm-field' }, [E('span', {}, _('Downlink cap (kbit/s, 0 = unlimited):')), downIn])
				]),
				E('div', {}, [E('span', { 'class': 'zsqm-muted' }, _('Common presets:')), hostPresetRow])
			]),
			E('div', { 'class': 'zsqm-modal-foot button-row right' }, [
				E('button', { 'type': 'button', 'class': 'btn cbi-button', 'click': ui.hideModal }, _('Cancel')),
				E('button', {
					'type': 'button',
					'class': 'btn cbi-button cbi-button-apply',
					'click': function() {
						var tgt = String(targetIn.value || '').trim();
						if (!tgt) {
							hostLimErrEl.textContent = _('Enter a valid client MAC or LAN IP address.');
							hostLimErrEl.style.display = '';
							return;
						}
						hostLimErrEl.style.display = 'none';
						var up = Math.max(0, parseInt(upIn.value, 10) || 0);
						var dn = Math.max(0, parseInt(downIn.value, 10) || 0);
						ui.hideModal();
						return self.runCtlAndRefresh(['host-limit', 'set', tgt, String(up), String(dn)],
							_('Saved and applied whole-device hardware MAC limit.'),
							{ kind: 'host', key: tgt });
					}
				}, _('Save Limit'))
			])
		], 'cbi-modal', 'zsqm-modal');
	},

	buildCapsSummaryTable: function(cd) {
		var self = this;
		var hls = Array.isArray(cd && cd.host_limits) ? cd.host_limits.filter(function(h) {
			return (Number(h.up_kbps) || 0) > 0 || (Number(h.down_kbps) || 0) > 0;
		}) : [];
		var fcs = Array.isArray(cd && cd.flow_caps) ? cd.flow_caps : [];
		if (!hls.length && !fcs.length)
			return '';

		var fmtCapPair = function(u, d) {
			var uk = Number(u) || 0, dk = Number(d) || 0;
			if (uk > 0 && dk > 0) return '↑ ' + fmtKbps(uk) + ' · ↓ ' + fmtKbps(dk);
			if (uk > 0) return '↑ ' + fmtKbps(uk) + ' ' + _('(upload only)');
			if (dk > 0) return '↓ ' + fmtKbps(dk) + ' ' + _('(download only)');
			return _('Unlimited');
		};

		var rows = [];
		hls.forEach(function(hl) {
			var targetKey = hl.mac || hl.ip || '';
			rows.push(E('tr', {}, [
				E('td', {}, E('span', { 'class': 'zsqm-badge zsqm-b-low' }, _('MAC bucket #') + (hl.slot !== undefined ? hl.slot : 0))),
				E('td', { 'style': 'font-family:monospace;font-size:12px;' },
					[(hl.mac || '-') + (hl.ip ? (' (' + hl.ip + ')') : '')]),
				E('td', {}, fmtCapPair(hl.up_kbps, hl.down_kbps)),
				E('td', { 'class': 'zsqm-muted' }, hl.programmed ? _('Active in hardware (persistent)') : _('Pending sync')),
				E('td', { 'style': 'text-align:right;white-space:nowrap;' }, [
					E('button', {
						'type': 'button',
						'class': 'cbi-button zsqm-btn-sm',
						'style': 'margin-right:4px;',
						'click': function() { self.openHostLimitModal(targetKey, hl.up_kbps || 0, hl.down_kbps || 0); }
					}, _('Edit')),
					E('button', {
						'type': 'button',
						'class': 'cbi-button cbi-button-remove zsqm-btn-sm',
						'click': function() {
							return self.runCtlAndRefresh(['host-limit', 'del', targetKey], _('Whole-device hardware MAC limit removed.'));
						}
					}, _('Remove'))
				])
			]));
		});

		fcs.forEach(function(fc) {
			var isL7 = (Number(fc.app_id) > 0 || Number(fc.cat_id) > 0);
			var lportStr = fc.lport ? (':' + fc.lport) : ':*';
			var pportStr = fc.pport ? (':' + fc.pport) : ':*';
			var matchDesc = isL7
				? (l10nLabel(cleanAppLabel(fc.app_name || (_('App#') + fc.app_id))) + ' · ' + (fc.mac ? (_('client') + ' ' + fc.mac) : _('Shared by all')))
				: (String(fc.proto || 'any').toUpperCase() + ' · ' + (fc.lan || '-') + lportStr + ' → ' + (fc.peer || 'any') + pportStr);
			rows.push(E('tr', {}, [
				E('td', {}, E('span', { 'class': 'zsqm-badge ' + (isL7 ? 'zsqm-b-vip' : 'zsqm-b-p2p') },
					(isL7 ? _('L7 app bucket #') : (fc.scope === 'group' ? _('Port group #') : _('Per-flow PLCR #'))) + fc.id)),
				E('td', { 'style': isL7 ? 'font-weight:600;font-size:12.5px;' : 'font-family:monospace;font-size:12px;' }, [matchDesc]),
				E('td', {}, fmtCapPair(fc.up_kbps, fc.down_kbps)),
				E('td', { 'class': 'zsqm-muted' }, _('linked') + ' ' + (fc.flows || 0) + ' ' + _('flows') + (fc.ttl_s ? (' ' + _('· remaining') + ' ' + fc.ttl_s + 's') : ' ' + _('· always active'))),
				E('td', { 'style': 'text-align:right;white-space:nowrap;' }, [
					E('button', {
						'type': 'button',
						'class': 'cbi-button cbi-button-remove zsqm-btn-sm',
						'click': function() {
							if (isL7) {
								var tgt = Number(fc.app_id) > 0 ? ('app:' + fc.app_id) : ('cat:' + fc.cat_id);
								return self.runCtlAndRefresh(['app-limit', 'del', tgt, fc.mac || 'any'], _('Removed L7 hardware limit bucket #') + fc.id + _('。'));
							}
							return self.runCtlAndRefresh(['flow-limit', 'del', String(fc.id)], _('Removed hardware PLCR rule #') + fc.id + _('。'));
						}
					}, _('Remove'))
				])
			]));
		});

		return E('div', { 'style': 'margin-bottom:14px;overflow-x:auto;' }, [
			E('div', { 'class': 'zsqm-text-sec', 'style': 'font-size:13px;font-weight:700;margin-bottom:6px;' },
				_('active hardware rate-limit rules (whole-device MAC buckets') + ' ' + hls.length + ' ' + _('· single-flow/port-group PLCR') + ' ' + fcs.length + ' ' + _('entries)')),
			E('table', { 'class': 'zsqm-table' }, [
				E('thead', {}, E('tr', {}, [
					E('th', {}, _('Type')),
					E('th', {}, _('Match (MAC / 5-tuple)')),
					E('th', {}, _('Hardware Bucket Quota')),
					E('th', {}, _('State / TTL')),
					E('th', { 'style': 'text-align:right;' }, _('Actions'))
				])),
				E('tbody', {}, rows)
			])
		]);
	},

	filterFlowsList: function(cd) {
		var self = this;
		var all = Array.isArray(cd && cd.connections) ? cd.connections.filter(function(c) {
			return c && typeof c === 'object';
		}) : [];
		var kw = String(self.connFilter || '').trim().toLowerCase();
		var qf = self.connQuickFilter || 'all';
		var filtered = all.filter(function(c) {
			if (qf === 'hw' && !(c.hw === 'zcam' || c.hw === 'ddr' || c.hw === 'npu'))
				return false;
			if (qf === 'active' && !((Number(c.up_kbps) || 0) > 0 || (Number(c.down_kbps) || 0) > 0 ||
				(Number(c.kbps) || 0) > 0 || (Number(c.pps) || 0) > 0))
				return false;
			if (qf === 'capped' && !(c.cap_id || (Number(c.up_kbps) || 0) > 0 || (Number(c.down_kbps) || 0) > 0))
				return false;
			if (kw) {
				var hay = [ c.proto, c.src, c.dst, c.sport, c.dport, c.lan_ip, c.peer_ip,
					'q' + c.queue, c.hw, c.origin, c.cap_id ? 'cap' : '' ].join(' ').toLowerCase();
				if (hay.indexOf(kw) < 0)
					return false;
			}
			return true;
		});
		return { all: all, filtered: filtered };
	},

	flowSortConnections: function(conns) {
		var FLOW_SORT_KEYS = {
			proto: function(c) { return String(c.proto || '').toUpperCase(); },
			queue: function(c) { return Number(c.queue) || 0; },
			rate: function(c) {
				return (Number(c.up_kbps) || 0) + (Number(c.down_kbps) || 0) + ((Number(c.up_kbps) || Number(c.down_kbps)) ? 0 : (Number(c.kbps) || 0));
			},
			bytes: function(c) { return Number(c.bytes) || 0; },
			pps: function(c) { return Number(c.pps) || 0; }
		};
		var sortKey = this.connSortKey;
		if (!FLOW_SORT_KEYS[sortKey]) sortKey = 'bytes';
		var sortDir = (Number(this.connSortDir) < 0) ? -1 : 1;
		var sortFn = FLOW_SORT_KEYS[sortKey];
		return conns.slice().sort(function(a, b) {
			var va = sortFn(a), vb = sortFn(b);
			if (typeof va === 'string' || typeof vb === 'string') {
				var sa = String(va), sb = String(vb);
				return (sa < sb ? -1 : (sa > sb ? 1 : 0)) * sortDir;
			}
			return ((Number(va) || 0) - (Number(vb) || 0)) * sortDir;
		});
	},

	flowRateText: function(c) {
		var uk = Number(c.up_kbps) || 0;
		var dk = Number(c.down_kbps) || 0;
		if (uk > 0 && dk > 0)
			return '↑ ' + fmtLiveRateKbps(uk) + ' · ↓ ' + fmtLiveRateKbps(dk);
		if (uk > 0)
			return '↑ ' + fmtLiveRateKbps(uk);
		if (dk > 0)
			return '↓ ' + fmtLiveRateKbps(dk);
		return fmtLiveRateKbps(c.kbps || 0);
	},

	flowCapText: function(c) {
		if (!c.cap_id) return '';
		var cu = Number(c.cap_up_kbps) || 0;
		var cd = Number(c.cap_down_kbps) || 0;
		if (cu > 0 && cd > 0) return _('Cap ↑') + fmtKbps(cu) + ' / ↓' + fmtKbps(cd);
		if (cu > 0) return _('Cap ↑') + fmtKbps(cu);
		if (cd > 0) return _('Cap ↓') + fmtKbps(cd);
		return '';
	},

	flowEndpointText: function(c) {
		return String(c.proto || '-').toUpperCase() + ' · ' +
			(c.src || '-') + ':' + (c.sport != null ? c.sport : '-') + ' → ' +
			(c.dst || '-') + ':' + (c.dport != null ? c.dport : '-');
	},

	renderFlowsEmptyState: function(totalAll, filteredBy) {
		var self = this;
		if (!totalAll) {
			return E('div', { 'class': 'zsqm-flow-empty' }, [
				E('div', { 'class': 'zsqm-flow-empty-title' }, _('No active connections')),
				E('div', { 'class': 'zsqm-muted' }, _('New connections through the device will appear here; click Refresh Now above to read manually.'))
			]);
		}
		return E('div', { 'class': 'zsqm-flow-empty' }, [
			E('div', { 'class': 'zsqm-flow-empty-title' }, _('No connections match the filters')),
			E('div', { 'class': 'zsqm-muted' }, _('%s connections in total; clear the keyword or switch the quick filter.').format(String(totalAll))),
			E('button', {
				'type': 'button',
				'class': 'cbi-button zsqm-btn-sm',
				'click': function() {
					self.connFilter = '';
					self.connQuickFilter = 'all';
					self.refreshActiveView(true);
				}
			}, _('Clear filters'))
		]);
	},

	renderFlowStats: function(s) {
		var offloadPct = s.count > 0 ? Math.round(s.hwCount * 100 / s.count) : 0;
		var cell = function(label, value, unit, foot, barPct) {
			return E('div', { 'class': 'zsqm-flow-stat' }, [
				E('div', { 'class': 'zsqm-flow-stat-label' }, [ txt(label) ]),
				E('div', { 'class': 'zsqm-flow-stat-value' }, [
					E('span', {}, [ txt(value) ]),
					unit ? E('span', { 'class': 'zsqm-flow-stat-unit' }, [ txt(unit) ]) : ''
				].filter(Boolean)),
				barPct != null ? E('div', { 'class': 'zsqm-flow-stat-bar' }, [
					E('div', { 'class': 'zsqm-flow-stat-bar-fill', 'style': 'width:' + clampFlowPct(barPct).toFixed(1) + '%;' })
				]) : '',
				E('div', { 'class': 'zsqm-flow-stat-foot' }, [ txt(foot) ])
			]);
		};
		var footConn = s.totalAll === s.count
			? _('All connections in this snapshot')
			: _('%s of %s match').format(String(s.count), String(s.totalAll));
		return E('div', { 'class': 'zsqm-flow-stats' }, [
			cell(_('Connections'), String(s.count), _('entries'), footConn, null),
			cell(_('Hardware offload'), String(s.hwCount), _('entries'),
				_('%s%% · ZCAM %s · SE-HASH %s').format(String(offloadPct), String(s.hwZcam), String(s.hwDdr)),
				offloadPct),
			cell(_('Live rate'), fmtLiveRateKbps(s.totalRate), '',
				s.activeRateCount > 0 ? _('%s connections with rate').format(String(s.activeRateCount)) : _('No live rate'),
				null),
			cell(_('Total traffic'), fmtBytes(s.totalBytes), '',
				_('%s pps · %s rate-limited').format(fmtCompactNum(s.totalPps), String(s.cappedCount)), null)
		]);
	},

	renderFlowInsights: function(conns) {
		var qBytes = [ 0, 0, 0, 0, 0, 0, 0, 0 ];
		var qFlows = [ 0, 0, 0, 0, 0, 0, 0, 0 ];
		var protoCount = {};
		conns.forEach(function(c) {
			var q = Number(c.queue);
			if (q >= 0 && q < 8) {
				qBytes[q] += Number(c.bytes) || 0;
				qFlows[q]++;
			}
			var p = String(c.proto || '-').toUpperCase();
			protoCount[p] = (protoCount[p] || 0) + 1;
		});
		var sumQB = qBytes.reduce(function(a, b) { return a + b; }, 0);
		var protoStr = Object.keys(protoCount).sort(function(a, b) { return protoCount[b] - protoCount[a]; })
			.slice(0, 4).map(function(k) { return k + ' ' + protoCount[k]; }).join(' · ');
		var segs = [];
		var legend = [];
		QUEUE_META.forEach(function(qm, idx) {
			if (!qFlows[idx] || (sumQB > 0 && !qBytes[idx])) return;
			var pct = sumQB > 0 ? (qBytes[idx] * 100 / sumQB) : 0;
			segs.push(E('span', {
				'class': 'zsqm-flow-dist-seg',
				'style': 'width:' + pct.toFixed(2) + '%;background:' + qm.color + ';',
				'title': 'Q' + idx + ' ' + qm.short + ' · ' + fmtBytes(qBytes[idx]) + ' · ' + qFlows[idx] + ' ' + _('connections')
			}));
			legend.push(E('div', { 'class': 'zsqm-flow-dist-legend-item' }, [
				E('div', { 'class': 'zsqm-flow-dist-top' }, [
					E('span', { 'class': 'zsqm-flow-qdot', 'style': 'background:' + qm.color + ';' }),
					E('span', { 'class': 'zsqm-flow-dist-name', 'title': 'Q' + idx + ' ' + qm.short }, [ txt('Q' + idx + ' ' + qm.short) ])
				]),
				E('span', { 'class': 'zsqm-flow-dist-val', 'title': fmtBytes(qBytes[idx]) + ' · ' + qFlows[idx] + ' ' + _('connections') + ' · ' + (sumQB > 0 ? Math.round(pct) : 0) + '%' }, [
					txt(fmtBytes(qBytes[idx]) + ' · ' + qFlows[idx] + ' ' + _('connections') + ' · ' + (sumQB > 0 ? Math.round(pct) : 0) + '%')
				])
			]));
		});
		var top = conns.slice().sort(function(a, b) {
			return (Number(b.bytes) || 0) - (Number(a.bytes) || 0);
		}).slice(0, 5);
		var maxBytes = top.length ? (Number(top[0].bytes) || 0) : 0;
		var topRows = top.map(function(c) {
			var bytes = Number(c.bytes) || 0;
			var pct = maxBytes > 0 ? clampFlowPct(bytes * 100 / maxBytes) : 0;
			var full = this && this.flowEndpointText ? this.flowEndpointText(c) : String(c.proto || '').toUpperCase();
			return E('div', { 'class': 'zsqm-flow-top-row' }, [
				E('div', { 'class': 'zsqm-flow-top-label', 'title': full }, [ txt(full) ]),
				E('div', { 'class': 'zsqm-flow-top-track' }, [
					E('div', { 'class': 'zsqm-flow-top-fill', 'style': 'width:' + pct.toFixed(1) + '%;' })
				]),
				E('span', { 'class': 'zsqm-flow-top-val' }, [ txt(fmtBytes(bytes)) ])
			]);
		}, this);
		return E('div', { 'class': 'zsqm-flow-insights' }, [
			E('div', { 'class': 'zsqm-flow-insight' }, [
				E('div', { 'class': 'zsqm-flow-insight-head' }, [
					E('strong', {}, _('Traffic by queue')),
					E('span', { 'class': 'zsqm-muted' }, [ txt(protoStr) ])
				]),
				segs.length ? E('div', { 'class': 'zsqm-flow-dist' }, segs) : E('div', { 'class': 'zsqm-muted' }, _('No queue data')),
				E('div', { 'class': 'zsqm-flow-dist-legend' }, legend)
			]),
			E('div', { 'class': 'zsqm-flow-insight' }, [
				E('div', { 'class': 'zsqm-flow-insight-head' }, [
					E('strong', {}, _('Top 5 connections by traffic')),
					E('span', { 'class': 'zsqm-muted' }, _('Sorted by total bytes'))
				]),
				top.length ? E('div', { 'class': 'zsqm-flow-top' }, topRows) : ''
			])
		]);
	},

	renderFlowTable: function(conns) {
		var self = this;
		var sortKey = self.connSortKey;
		if (!({ proto: 1, queue: 1, rate: 1, bytes: 1, pps: 1 })[sortKey]) sortKey = 'bytes';
		var sortDir = (Number(self.connSortDir) < 0) ? -1 : 1;
		var maxBytes = 0;
		conns.forEach(function(c) { var b = Number(c.bytes) || 0; if (b > maxBytes) maxBytes = b; });
		var sortHeader = function(key, label) {
			var active = (sortKey === key);
			return E('th', {
				'class': 'zsqm-sort-th' + (active ? ' is-sorted' : ''),
				'role': 'columnheader',
				'aria-sort': active ? (sortDir < 0 ? 'descending' : 'ascending') : 'none',
				'title': active ? _('Click to toggle ascending / descending') : _('Click to sort by this column'),
				'click': function() {
					if (self.connSortKey === key)
						self.connSortDir = -self.connSortDir;
					else {
						self.connSortKey = key;
						self.connSortDir = (key === 'proto' || key === 'queue') ? 1 : -1;
					}
					self.refreshActiveView(true);
				}
			}, [
				E('span', { 'class': 'zsqm-sort-label' }, [ label ]),
				active ? E('span', { 'class': 'zsqm-sort-arrow', 'aria-hidden': 'true' }, [ sortDir < 0 ? '▼' : '▲' ]) : null
			].filter(function(x) { return x != null; }));
		};
		return E('div', { 'class': 'zsqm-table-wrap zsqm-flows-scroll' }, [
			E('table', { 'class': 'zsqm-table zsqm-flows-table' }, [
				E('colgroup', {}, [
					E('col', { 'style': 'width:54px;' }),
					E('col', {}),
					E('col', { 'style': 'width:124px;' }),
					E('col', { 'style': 'width:66px;' }),
					E('col', { 'style': 'width:120px;' }),
					E('col', { 'style': 'width:154px;' }),
					E('col', { 'style': 'width:88px;' })
				]),
				E('thead', {}, E('tr', {}, [
					sortHeader('proto', _('Protocol')),
					E('th', {}, _('5-tuple (source → destination)')),
					sortHeader('queue', _('Queue')),
					E('th', {}, _('Offload')),
					sortHeader('rate', _('Live rate')),
					sortHeader('bytes', _('Traffic / PPS')),
					E('th', { 'style': 'text-align:right;' }, _('Limit'))
				])),
				E('tbody', {}, conns.slice(0, 80).map(function(c) {
					var q = Number(c.queue);
					var qm = (q >= 0 && q < 8) ? QUEUE_META[q] : QUEUE_META[4];
					var isHw = (c.hw === 'zcam' || c.hw === 'ddr' || c.hw === 'npu');
					var bytes = Number(c.bytes) || 0;
					var bw = maxBytes > 0 ? (bytes * 100 / maxBytes) : 0;
					var fullEp = self.flowEndpointText(c);
					var origin = String(c.origin == null ? '' : c.origin).trim();
					var rateText = self.flowRateText(c);
					var activeRate = ((Number(c.up_kbps) || 0) + (Number(c.down_kbps) || 0) + (Number(c.kbps) || 0)) > 0;
					var capText = self.flowCapText(c);
					return E('tr', { 'class': 'zsqm-flow-row' }, [
						E('td', {}, [ E('span', { 'class': 'zsqm-flow-proto' }, [ txt(String(c.proto || '-').toUpperCase()) ]) ]),
						E('td', { 'class': 'zsqm-flow-endpoint-cell' }, [
							E('div', { 'class': 'zsqm-flow-ep', 'title': fullEp }, [ txt(fullEp) ]),
							(origin && origin !== 'default') ? E('div', { 'class': 'zsqm-flow-origin' }, [ txt(_('Detected:') + origin) ]) : ''
						].filter(Boolean)),
						E('td', {}, [
							E('span', { 'class': 'zsqm-flow-q' }, [
								E('span', { 'class': 'zsqm-flow-qdot', 'style': 'background:' + qm.color + ';' }),
								txt('Q' + (q >= 0 && q < 8 ? q : 4) + ' ' + qm.short)
							])
						]),
						E('td', {}, [
							E('span', { 'class': 'zsqm-flow-hw' + (isHw ? ' is-hw' : '') }, [
								txt(isHw ? String(c.hw).toUpperCase() : (c.hw === 'ft' ? _('Software fast path') : _('Slow-path inspect')))
							])
						]),
						E('td', {}, [
							E('div', { 'class': 'zsqm-flow-rate' + (activeRate ? ' is-active' : '') },
								rateText.split(' · ').map(function(line) { return E('div', {}, [ txt(line) ]); })),
							capText ? E('div', { 'class': 'zsqm-flow-cap' }, [ txt(capText) ]) : ''
						].filter(Boolean)),
						E('td', {}, [
							E('div', { 'class': 'zsqm-flow-bytes-head' }, [
								E('strong', {}, [ txt(fmtBytes(bytes)) ]),
								E('span', { 'class': 'zsqm-flow-pps' }, [ txt((Number(c.pps) || 0) + ' pps') ])
							]),
							E('div', { 'class': 'zsqm-flow-bytes-track' }, [
								E('div', { 'class': 'zsqm-flow-bytes-fill', 'style': 'width:' + clampFlowPct(bw).toFixed(1) + '%;' })
							])
						]),
						E('td', { 'class': 'zsqm-flow-actions' }, [
							E('button', {
								'type': 'button',
								'class': 'cbi-button zsqm-btn-sm',
								'click': function() { self.openFlowLimitModal(c); }
							}, _('Limit')),
							c.cap_id ? E('button', {
								'type': 'button',
								'class': 'cbi-button cbi-button-remove zsqm-btn-sm',
								'style': 'margin-left:4px;',
								'click': function() {
									return self.runCtlAndRefresh(['flow-limit', 'del', String(c.cap_id)], _('Flow hardware limit removed.'));
								}
							}, _('Remove')) : ''
						])
					]);
				}))
			])
		]);
	},

	renderFlowsBody: function(cd) {
		var self = this;
		var f = self.filterFlowsList(cd);
		var conns = self.flowSortConnections(f.filtered);
		var stats = {
			totalAll: f.all.length,
			count: conns.length,
			hwCount: 0, hwZcam: 0, hwDdr: 0,
			activeRateCount: 0, totalRate: 0, cappedCount: 0,
			totalBytes: 0, totalPps: 0
		};
		conns.forEach(function(c) {
			if (c.hw === 'zcam' || c.hw === 'ddr' || c.hw === 'npu') {
				stats.hwCount++;
				if (c.hw === 'zcam') stats.hwZcam++;
				else if (c.hw === 'ddr') stats.hwDdr++;
			}
			var up = Number(c.up_kbps) || 0;
			var dn = Number(c.down_kbps) || 0;
			var rate = (up + dn) || (Number(c.kbps) || 0);
			if (rate > 0 || (Number(c.pps) || 0) > 0) stats.activeRateCount++;
			stats.totalRate += rate;
			if (c.cap_id || up > 0 || dn > 0) stats.cappedCount++;
			stats.totalBytes += Number(c.bytes) || 0;
			stats.totalPps += Number(c.pps) || 0;
		});
		var nodes = [ self.renderFlowStats(stats) ];
		if (!conns.length) {
			nodes.push(self.renderFlowsEmptyState(f.all.length));
		} else {
			nodes.push(self.renderFlowInsights(conns));
			nodes.push(self.renderFlowTable(conns));
			if (conns.length > 80) {
				nodes.push(E('div', { 'class': 'zsqm-flow-limit-note' },
					[ txt(_('Showing the first 80 connections; adjust filters or sorting to see more.')) ]));
			}
		}
		return E('div', { 'class': 'zsqm-flows-body' }, nodes);
	},

	renderFlowsPanel: function() {
		var self = this;
		var cd = self.lastConns || { connections: [], flow_caps: [], host_limits: [] };
		var capsWrap = E('div', {}, [ self.buildCapsSummaryTable(cd) ]);
		var bodyHost = E('div', { 'class': 'zsqm-flows-body-host' }, [ self.renderFlowsBody(cd) ]);

		var filterIn = E('input', {
			'class': 'cbi-input-text zsqm-flow-search-input',
			'type': 'search',
			'value': self.connFilter,
			'placeholder': _('Filter: protocol, IP, port, queue or cap'),
			'aria-label': _('Filter live connections'),
			'autocomplete': 'off',
			'input': function(ev) {
				self.connFilter = String(ev.target.value || '').slice(0, 120);
				dom.content(bodyHost, [ self.renderFlowsBody(self.lastConns || {}) ]);
			}
		});

		var quickDefs = [
			{ key: 'all', label: _('All') },
			{ key: 'hw', label: _('Hardware offload') },
			{ key: 'active', label: _('With rate') },
			{ key: 'capped', label: _('Rate-limited') }
		];
		var quickChips = quickDefs.map(function(qd) {
			var on = (self.connQuickFilter || 'all') === qd.key;
			return E('button', {
				'type': 'button',
				'class': 'zsqm-flow-quick-btn' + (on ? ' is-active' : ''),
				'aria-pressed': on ? 'true' : 'false',
				'click': function() {
					self.connQuickFilter = qd.key;
					self.refreshActiveView(true);
				}
			}, qd.label);
		});

		var allConns = Array.isArray(cd.connections) ? cd.connections.length : 0;
		var totalText = _('Total %s · ZCAM %s · SE-HASH %s · PLCR buckets %s/%s').format(
			String(Number(cd.total) || allConns), String(Number(cd.hw_zcam) || 0),
			String(Number(cd.hw_ddr) || 0), String(Number(cd.cap_buckets) || 0),
			String(Number(cd.cap_buckets_max) || 2028));

		var hasCaps = ((cd.flow_caps || []).length > 0) ||
			((cd.host_limits || []).some(function(h) { return (Number(h.up_kbps) || 0) > 0 || (Number(h.down_kbps) || 0) > 0; }));

		return E('div', { 'class': 'zsqm-card zsqm-flows-panel' }, [
			E('div', { 'class': 'zsqm-flows-head' }, [
				E('div', { 'class': 'zsqm-flows-head-main' }, [
					E('div', { 'class': 'zsqm-sec-title' }, _('Live connections & hardware flows')),
					E('div', { 'class': 'zsqm-muted' }, [ txt(totalText) ])
				]),
				E('div', { 'class': 'zsqm-btn-row' }, [
					E('button', {
						'type': 'button',
						'class': 'cbi-button cbi-button-add',
						'click': function() { self.openHostLimitModal('', 0, 50000); }
					}, _('Add Device Limit')),
					E('button', {
						'type': 'button',
						'class': 'cbi-button',
						'click': function() {
							return self.runCtlAndRefresh(['unlearn', 'all'], _('Cleared OAF endpoint classification cache; new flows will match rules again.'));
						}
					}, _('Clear OAF Cache')),
					hasCaps ? E('button', {
						'type': 'button',
						'class': 'cbi-button cbi-button-reset',
						'click': function() {
							if (self.isReadOnly()) {
								self.setFeedback('warn', _('This account is read-only'), _('Cannot clear hardware limit rules.'));
								self.refreshActiveView(true);
								return;
							}
							return Promise.all([
								fs.exec('/usr/sbin/sqm-npu-ctl', self.withSession(['flow-limit', 'clear'])),
								fs.exec('/usr/sbin/sqm-npu-ctl', self.withSession(['app-limit', 'clear']))
							]).then(function() {
								return self.runCtlAndRefresh(['host-limit', 'clear'], _('Cleared all per-flow, group, and MAC hardware rate limits.'));
							});
						}
					}, _('Clear All Caps')) : ''
				].filter(Boolean))
			]),
			E('div', { 'class': 'zsqm-flow-toolbar' }, [
				E('div', { 'class': 'zsqm-flow-search-wrap' }, [
					iconSvg('search', 15, 'zsqm-flow-search-ico'),
					filterIn
				]),
				E('div', { 'class': 'zsqm-flow-quick', 'role': 'group', 'aria-label': _('Quick filters') }, quickChips)
			]),
			capsWrap,
			bodyHost
		]);
	},

	applyWeightsHot: function(weightsArr) {
		var self = this;
		var draft = weightsArr.map(function(w) { return parseInt(w, 10) || 16384; });
		var joined = draft.map(String).join(' ');
		self.weightDraft = draft;
		self.syncFormMapField('wan_weights', joined, false, true);
		var formMask = (self.wanSection && typeof self.wanSection.formvalue === 'function')
			? self.wanSection.formvalue('wan', 'strict_mask')
			: null;
		var maskEl = (formMask == null && typeof document !== 'undefined')
			? (document.getElementById('widget.cbid.sqm-npu.wan.strict_mask') ||
			   document.querySelector('[name="cbid.sqm-npu.wan.strict_mask"]'))
			: null;
		var fromForm = (formMask != null) || !!(maskEl && typeof maskEl.value === 'string');
		var rawMask = (formMask != null)
			? String(formMask).trim()
			: ((maskEl && typeof maskEl.value === 'string')
				? String(maskEl.value).trim()
				: String(uci.get('sqm-npu', 'wan', 'strict_mask') || '').trim());
		var strictMask = 0;
		if (/^(?:0x[0-9a-fA-F]{1,2}|[0-9]{1,3})$/.test(rawMask)) {
			var parsedMask = parseInt(rawMask, (rawMask.indexOf('0x') === 0 || rawMask.indexOf('0X') === 0) ? 16 : 10);
			if (!isNaN(parsedMask) && parsedMask >= 0 && parsedMask <= 255)
				strictMask = parsedMask;
		}
		if (!fromForm && strictMask === 0 && uci.get('sqm-npu', 'wan', 'strict_q0') === '1')
			strictMask = 1;
		var strictArg = String(strictMask);
		var splitLive = !!(self.lastStatus && self.lastStatus.config && self.lastStatus.config.queue_split);
		return self.runCtlAndRefresh(
			['set-weights'].concat(joined.split(' ')).concat([strictArg]),
			splitLive
				? _('Updated NPU Q0–Q7 scheduler weights without flushing hardware flows.')
				: _('Q0–Q7 queue weights saved; currently even queues, they take effect once OAF rules are loaded and the queue split activates.')
		).then(function() {
			uci.unload('sqm-npu');
			return uci.load('sqm-npu');
		}).then(function() {
			if (self.weightDraft === draft)
				self.weightDraft = null;
			self.refreshActiveView(true);
		}, function() {
			if (self.weightDraft === draft)
				self.weightDraft = null;
			self.refreshActiveView(true);
		});
	},

	/*
	 * Runs a sqm-npu-ctl mutation and refreshes the panel afterwards.
	 *
	 * verifyOpts is optional. When the command reports success but the
	 * hardware list does not actually contain the new entry, the daemon
	 * accepted the request without programming the NPU (a stale MAC, a
	 * full policer pool, a queue that does not exist). Reporting only
	 * "success" there would be misleading, so the outcome is checked
	 * against the status snapshot and a warning is raised instead.
	 */
	runCtlAndRefresh: function(args, okMsg, verifyOpts) {
		var self = this;
		if (self.isReadOnly()) {
			self.setFeedback('warn', _('This account is read-only'), _('Ask an administrator to grant the luci-app-zte-sqm-write access group before making changes.'));
			self.refreshActiveView(true);
			return Promise.resolve();
		}
		var action = self.describeCtlAction(args);
		self.busyCount++;
		self.setFeedback('info', _('Running') + action + '…', _('Device state will be read back when done.'));
		self.refreshActiveView(true);
		var done = function(level, title, detail) {
			self.busyCount = Math.max(0, self.busyCount - 1);
			self.setFeedback(level, title, detail);
			self.refreshActiveView(true);
		};
		var quietToast = !!(verifyOpts && verifyOpts.quietToast);
		var hasVerify = !!(verifyOpts && verifyOpts.kind);
		return fs.exec('/usr/sbin/sqm-npu-ctl', self.withSession(args)).then(function(res) {
			if (res && res.code !== 0)
				throw new Error((res.stderr || res.stdout || '').trim() || ('exit ' + res.code));
			return self.fetchPanelData().then(function() {
				if (!hasVerify) {
					if (okMsg && !quietToast) ui.addTimeLimitedNotification(null, E('p', {}, [okMsg]), 3000, 'notice');
					done('ok', okMsg || (action + _('Success')), '');
					return;
				}
				var found = !verifyOpts.needsSqm && self.verifyCtlOutcome(verifyOpts);
				if (found) {
					if (okMsg && !quietToast) ui.addTimeLimitedNotification(null, E('p', {}, [okMsg]), 3000, 'notice');
					done('ok', okMsg || (action + _('Success')), '');
					return;
				}
				var why = verifyOpts.notFoundMsg ||
					_('The command succeeded but the rule is not present in the hardware list, so it did not take effect.');
				if (!quietToast) {
					ui.addNotification(null, E('p', {}, [
						E('strong', {}, [_('Command reported success but the rule did not take effect.')]),
						E('div', { 'class': 'zsqm-muted', 'style': 'margin-top:4px;' }, [why])
					]), 'warning');
				}
				done('warn', _('Command succeeded, but the change is not yet reflected in device state'), why);
			});
		}).catch(function(err) {
			var msg = (err && err.message ? err.message : String(err));
			if (!quietToast)
				ui.addNotification(null, E('p', {}, [_('Operation failed:') + msg]), 'danger');
			done('danger', action + _('Failed'), msg);
		});
	},

	/*
	 * Checks a freshly written rule against the status snapshot.
	 *
	 * kind: 'host'  -> host_limits entry (fields: mac / ip / programmed)
	 *       'flow'  -> flow_caps entry
	 *       'app'   -> app_limits entry
	 *
	 * The daemon resolves the target to a MAC before programming it, so
	 * a rule requested by IP has to be matched by the IP the daemon
	 * reports back. Entries carry a "programmed" flag: a rule that is
	 * known but not programmed did not reach the hardware.
	 */
	verifyCtlOutcome: function(opts) {
		var st = this.lastStatus || {};
		var list = null;
		if (opts.kind === 'host')
			list = Array.isArray(st.host_limits) ? st.host_limits : null;
		else if (opts.kind === 'flow')
			list = Array.isArray(st.flow_caps) ? st.flow_caps : null;
		else if (opts.kind === 'app')
			list = Array.isArray(st.app_limits) ? st.app_limits : null;
		if (!list)
			/* The daemon does not expose this list in status; the
			 * command's own exit code is the only signal we have. */
			return true;

		var key = opts.key;
		var matched = null;
		if (opts.kind === 'app') {
			var ks = String(key == null ? '' : key).trim();
			var am = /^app:(\d+)$/i.exec(ks);
			var cm = /^cat:(\d+)$/i.exec(ks);
			var wantMac = String(opts.mac || '').trim().toLowerCase();
			if (wantMac === 'any' || wantMac === '*') wantMac = '';
			for (var ai = 0; ai < list.length; ai++) {
				var ait = list[ai] || {};
				var hit = false;
				if (am)
					hit = Number(ait.app_id) === Number(am[1]);
				else if (cm)
					hit = Number(ait.app_id || 0) === 0 && Number(ait.cat_id) === Number(cm[1]);
				else if (ks) {
					var kl = ks.toLowerCase();
					hit = (ait.id !== undefined && String(ait.id).toLowerCase() === kl) ||
						(ait.app_name !== undefined && String(ait.app_name).toLowerCase() === kl) ||
						(ait.label !== undefined && String(ait.label).toLowerCase() === kl) ||
						(ait.app_id !== undefined && String(ait.app_id) === ks);
				}
				if (!hit) continue;
				if (wantMac && String(ait.mac || '').toLowerCase() !== wantMac) continue;
				matched = ait;
				break;
			}
		} else if (opts.kind === 'flow') {
			var wantScope = opts.scope ? String(opts.scope).toLowerCase() : '';
			var wantProto = opts.proto ? String(opts.proto).toLowerCase() : '';
			var wantLan = opts.lan ? String(opts.lan).toLowerCase() : '';
			var wantPeer = opts.peer ? String(opts.peer).toLowerCase() : '';
			for (var fi = 0; fi < list.length; fi++) {
				var fit = list[fi] || {};
				if (wantScope && String(fit.scope || '').toLowerCase() !== wantScope) continue;
				if (wantProto && wantProto !== 'any' && String(fit.proto || '').toLowerCase() !== wantProto) continue;
				if (wantLan && String(fit.lan || '').toLowerCase() !== wantLan) continue;
				if (opts.lport !== undefined && Number(fit.lport || 0) !== Number(opts.lport)) continue;
				if (wantPeer && String(fit.peer || '').toLowerCase() !== wantPeer) continue;
				if (opts.pport !== undefined && Number(fit.pport || 0) !== Number(opts.pport)) continue;
				matched = fit;
				break;
			}
		} else {
			for (var i = 0; i < list.length; i++) {
				var it = list[i] || {};
				if (key === undefined || key === null) {
					matched = matched || it;
					continue;
				}
				if (opts.field) {
					if (it[opts.field] !== undefined &&
					    String(it[opts.field]).toLowerCase() === String(key).toLowerCase()) {
						matched = it;
						break;
					}
					continue;
				}
				if (it.mac !== undefined && String(it.mac).toLowerCase() === String(key).toLowerCase()) {
					matched = it;
					break;
				}
				if (it.ip !== undefined && it.ip && String(it.ip).toLowerCase() === String(key).toLowerCase()) {
					matched = it;
					break;
				}
				if (it.id !== undefined && String(it.id) === String(key)) {
					matched = it;
					break;
				}
				if (it.lan_ip !== undefined && String(it.lan_ip).toLowerCase() === String(key).toLowerCase()) {
					matched = it;
					break;
				}
			}
		}
		if (!matched)
			return false;
		/* A known-but-unprogrammed entry means the rule was recorded
		 * but never reached the hardware. */
		if (matched.programmed === false)
			return false;
		return true;
	},

	buildMacSnapArgs: function() {
		if (this.activePanel === 'behavior' && this.histRangeMode !== 'today') {
			var hist = (this.lastMacSnap && this.lastMacSnap.history) || {};
			var today = resolveSafeTodayYmd(hist);
			if (this.histRangeMode === '7d')
				return ['mac-snap', shiftYmd(today, -6), today];
			if (this.histRangeMode === '30d')
				return ['mac-snap', shiftYmd(today, -29), today];
			if (this.histStart && this.histEnd)
				return ['mac-snap', this.histStart, this.histEnd];
		}
		return ['mac-snap'];
	},

	fetchPanelData: function(fromPoll) {
		var self = this;
		var seq = ++self.panelReqSeq;
		var reqPanel = self.activePanel;
		var wantMac = (reqPanel === 'behavior');
		if (reqPanel === 'overview') {
			self.overviewPollTick++;
			wantMac = (!fromPoll || !self.lastMacSnap || (self.overviewPollTick % 2) === 0);
		} else if (reqPanel === 'schedule') {
			wantMac = (!fromPoll || !self.lastMacSnap);
		}
		var wantFlows = (reqPanel === 'flows');
		var wantHistory = (reqPanel === 'audit' && !fromPoll);
		var wantAlerts = (reqPanel === 'audit' && !fromPoll);
		var tasks = [self.execJsonStrict(['status'])];
		if (wantMac)
			tasks.push(self.execJson(self.buildMacSnapArgs(), self.lastMacSnap || { clients: [], rules: [] }));
		else
			tasks.push(Promise.resolve(null));

		if (wantFlows)
			tasks.push(self.execJson(['connections'], self.lastConns || {}));
		else
			tasks.push(Promise.resolve(null));

		if (wantHistory)
			tasks.push(self.execJson(['history'], self.lastHistory || { available: false, entries: [] }));
		else
			tasks.push(Promise.resolve(null));

		if (wantAlerts)
			tasks.push(self.execJson(['alerts'], self.lastAlerts || { available: false, entries: [] }));
		else
			tasks.push(Promise.resolve(null));

		return Promise.all(tasks).then(function(res) {
			if (seq !== self.panelReqSeq)
				return;
			if (res[0]) self.lastStatus = res[0];
			if (wantMac && res[1]) {
				self.lastMacSnap = res[1];
				self.processOnlineEvents(res[1]);
			}
			if (wantFlows && res[2]) self.lastConns = res[2];
			if (wantHistory && res[3]) self.lastHistory = res[3];
			if (wantAlerts && res[4]) self.lastAlerts = res[4];
			self.pollError = '';
			self.lastRefreshTs = Date.now();
			self.refreshActiveView(true);
		}).catch(function(err) {
			if (seq !== self.panelReqSeq)
				return;
			self.pollError = (err && err.message ? err.message : String(err || _('Unknown error')));
			self.lastRefreshTs = Date.now();
			if (self.dashRoot)
				self.refreshActiveView(true);
		});
	},

	syncMapVisibility: function() {
		/*
		 * The configuration form lives in its own panel. Keeping it out
		 * of the overview means the monitoring view is not buried under
		 * a long form, and the header Save / Apply actions only show up
		 * where they actually apply.
		 */
		var showMap = (this.activePanel === 'config');
		if (this.mapWrap)
			this.mapWrap.style.display = showMap ? '' : 'none';
		if (typeof document !== 'undefined') {
			var actions = document.querySelector('.cbi-page-actions');
			if (actions)
				actions.style.display = (showMap && !this.isReadOnly()) ? '' : 'none';
		}
	},

	refreshActiveView: function(fromPoll) {
		var self = this;
		if (!this.dashRoot || !this.customTextRef) return;
		loadIconPack(this.lastStatus && this.lastStatus.config, function() {
			self.refreshActiveView(true);
		});

		/* Keep the flow table's inner scroll position across panel rebuilds. */
		var existFlowsScroll = (this.activePanel === 'flows' && this.dashRoot.querySelector)
			? this.dashRoot.querySelector('.zsqm-flows-scroll') : null;
		if (existFlowsScroll)
			this.flowScrollTop = existFlowsScroll.scrollTop;
		else if (this.activePanel !== 'flows')
			this.flowScrollTop = 0;

		/* Self-heal stale hover flag if the previous .zsqm-dev-list lost hover or was detached */
		var existList = this.dashRoot.querySelector ? this.dashRoot.querySelector('.zsqm-dev-list') : null;
		if (this.devListHovered &&
		    (!existList || (typeof existList.matches === 'function' && !existList.matches(':hover'))))
			this.devListHovered = false;

		/* If user is actively hovering/scrolling the client list during a background poll,
		 * update client traffic labels in-place and only swap the right-hand detail column
		 * so the scrollable client list NEVER jumps or loses click targets! */
		if (fromPoll && this.activePanel === 'behavior' &&
		    (this.devListHovered || Date.now() < this.devListHoldUntil)) {
			var existRight = this.dashRoot.querySelector('.zsqm-behavior-right');
			if (existList && existRight) {
				var ms = this.lastMacSnap || { clients: [] };
				var clients = Array.isArray(ms.clients) ? ms.clients : [];
				var allAgg = this.buildAggregatedClient(clients);
				var byMac = { ALL: allAgg };
				clients.forEach(function(c) { if (c && c.mac) byMac[c.mac] = c; });
				var items = existList.querySelectorAll('.zsqm-dev-item[data-mac]');
				for (var i = 0; i < items.length; i++) {
					var mc = byMac[items[i].getAttribute('data-mac')];
					if (!mc) continue;
					var totEl = items[i].querySelector('.zsqm-dev-tot');
					if (totEl) totEl.textContent = fmtBytes((Number(mc.rx_bytes) || 0) + (Number(mc.tx_bytes) || 0));
					var rxtxEl = items[i].querySelector('.zsqm-dev-rxtx');
					if (rxtxEl) rxtxEl.textContent = '↓ ' + fmtBytes(mc.rx_bytes) + ' · ↑ ' + fmtBytes(mc.tx_bytes);
				}
				var freshBehavior = this.renderBehaviorPanel();
				var freshRight = freshBehavior.querySelector ? freshBehavior.querySelector('.zsqm-behavior-right') : null;
				if (freshRight && existRight.parentNode)
					existRight.parentNode.replaceChild(freshRight, existRight);
				this.syncMapVisibility();
				return;
			}
		}

		if (existList)
			this.devListScrollTop = existList.scrollTop;
		/* Full DOM replacement detaches old devListEl so mouseleave will never fire */
		this.devListHovered = false;

		var panelNode;
		if (this.activePanel === 'behavior')
			panelNode = this.renderBehaviorPanel();
		else if (this.activePanel === 'schedule')
			panelNode = this.renderSchedulePanel();
		else if (this.activePanel === 'rules')
			panelNode = this.renderRulesPanel(this.customTextRef);
		else if (this.activePanel === 'flows')
			panelNode = this.renderFlowsPanel();
		else if (this.activePanel === 'audit')
			panelNode = this.renderAuditPanel();
		else if (this.activePanel === 'drill')
			panelNode = this.renderDrillPanel();
		else if (this.activePanel === 'config')
			/* The configuration form is rendered separately (see the
			 * mapWrap below); the stage only keeps the shared header. */
			panelNode = E('div', { 'class': 'zsqm-config-hint' }, [
				E('div', { 'class': 'zsqm-muted' },
					_('Settings are in the "Core Shaping & Advanced Parameters" form below, in 4 groups: Basic Settings, L4S & Color-Aware H-QoS, Autorate, Advanced.') +
					_('After saving, click "Save & Apply" at the top of the page to push to NPU hardware.') +
					_('Hardware shaping bucket cap is about 2028; keep usage below 80%.'))
			]);
		else
			panelNode = this.renderOverviewPanel();

		/* Reuse the hero/navigation DOM when its content signature is unchanged so
		 * a 3-second poll never rebuilds the tab strip or drops hover/focus. */
		var newHero = this.renderHeroAndTabs();
		var panelStage = this.panelEl;
		if (!panelStage) {
			panelStage = this.panelEl = E('div', { 'class': 'zsqm-panel-stage' });
		}
		if (this.heroEl && this.heroEl.parentNode === this.dashRoot && panelStage.parentNode === this.dashRoot &&
		    this.heroEl.__zsqmSig === newHero.__zsqmSig) {
			var live = newHero.__zsqmLive || {};
			var fresh = this.heroEl.querySelector ? this.heroEl.querySelector('.zsqm-freshness') : null;
			if (fresh) {
				fresh.textContent = live.text || '';
				fresh.className = 'zsqm-freshness' + (live.cls || '');
				if (live.title !== undefined)
					fresh.setAttribute('title', live.title);
			}
		} else {
			this.heroEl = newHero;
			if (panelStage.parentNode !== this.dashRoot) {
				dom.content(this.dashRoot, [ this.heroEl, panelStage ]);
			} else {
				this.dashRoot.replaceChild(this.heroEl, this.dashRoot.firstChild);
			}
		}
		dom.content(panelStage, [ panelNode ]);

		if (this.activePanel === 'behavior' && this.devListScrollTop > 0) {
			var newDevList = this.dashRoot.querySelector ? this.dashRoot.querySelector('.zsqm-dev-list') : null;
			if (newDevList)
				newDevList.scrollTop = this.devListScrollTop;
		}
		if (this.activePanel === 'flows' && this.flowScrollTop > 0) {
			var newFlows = panelStage.querySelector ? panelStage.querySelector('.zsqm-flows-scroll') : null;
			if (newFlows) {
				newFlows.scrollTop = this.flowScrollTop;
				if (typeof requestAnimationFrame === 'function')
					requestAnimationFrame(function() {
						if (newFlows.scrollTop !== self.flowScrollTop)
							newFlows.scrollTop = self.flowScrollTop;
					});
			}
		}
		this.syncMapVisibility();
	},


	render: function(data) {
		var self = this;
		self.lastStatus = data[1] || {};
		self.lastMacSnap = data[2] || { clients: [], rules: [] };
		self._devOnlineMap = null;
		self.processOnlineEvents(self.lastMacSnap);
		self.lastHistory = data[3] || { available: true, entries: [] };
		self.lastAlerts = data[4] || { available: true, entries: [], unacked: 0, active: 0 };
		self.customTextRef = { value: '', dirty: false };
		self.netAliasMap = {};
		self.guideDismissed = false;
		/* Reset per-page feedback and load persisted drill snapshots. */
		self.lastFeedback = null;
		self.busyCount = 0;
		self.lastRefreshTs = (data && data[1] && Object.keys(data[1]).length) ? Date.now() : 0;
		self.pollError = '';
		self.drillSnaps = sqmDrill.loadSnaps();
		self.flowScrollTop = 0;
		self.heroEl = null;
		self.panelEl = null;
		self.drillSelected = [];
		self.drillSelectionInit = false;
		self.drillForm = { scene: 'baseline', note: '' };
		self.drillImportError = '';
		L.resolveDefault(network.getNetworks(), []).then(function(nets) {
			self.netAliasMap = self.buildNetAliasMap(nets);
		});

		var styleEl = E('style', {}, STYLESHEET);
		self.dashRoot = E('div', { 'class': 'zsqm-wrap' + (self.isReadOnly() ? ' is-readonly' : '') });
		self.refreshActiveView();

		poll.add(function() {
			if (self.pollPaused) return Promise.resolve();
			if (typeof document !== 'undefined' && document.hidden) return Promise.resolve();
			/* Never clobber textarea editing on Rules tab, drill inputs/comparison
			 * selection, historical date views, or active inputs inside dashboard */
			if (self.activePanel === 'rules' || self.activePanel === 'drill') return Promise.resolve();
			if (self.activePanel === 'behavior' && self.histRangeMode !== 'today') return Promise.resolve();
			var ae = (typeof document !== 'undefined') ? document.activeElement : null;
			if (ae && self.dashRoot && typeof self.dashRoot.contains === 'function' &&
			    self.dashRoot.contains(ae) &&
			    (ae.tagName === 'INPUT' || ae.tagName === 'TEXTAREA' || ae.tagName === 'SELECT'))
				return Promise.resolve();
			return self.fetchPanelData(true);
		}, 3);

		var m = new form.Map('sqm-npu', '', '');
		var s = m.section(form.NamedSection, 'wan', 'wan', _('Core Shaping & Advanced Parameters'));
		self.wanSection = s;
		s.addremove = false;
		s.anonymous = true;

		s.tab('basic', _('Basic Settings'));
		s.tab('hqos', _('L4S & Color-Aware H-QoS'));
		s.tab('autorate', _('Autorate'));
		s.tab('advanced', _('Advanced'));

		var o;

		var validateEightInts = function(value, min, max, label, sepRe) {
			var v = String(value == null ? '' : value).trim();
			if (!v) return true;
			var parts = v.split(sepRe || /[\s,]+/);
			if (parts.length !== 8)
				return label + ' ' + _('needs exactly 8 integers (Q0-Q7).');
			for (var i = 0; i < parts.length; i++) {
				if (!/^\d+$/.test(parts[i]))
					return label + ' ' + _('must be an integer.');
				var nv = Number(parts[i]);
				if (nv < min || nv > max)
					return label + ' ' + _('each value must be between') + ' ' + min + '–' + max + ' ' + _('to') + ' ';
			}
			return true;
		};
		var readPcqFormNumber = function(section_id, optName) {
			var fv = s.formvalue(section_id, optName);
			if (fv == null)
				fv = uci.get('sqm-npu', section_id, optName);
			var raw = String(fv == null ? '' : fv).trim();
			if (raw === '')
				return { valid: true, num: 0 };
			if (!/^\d+$/.test(raw))
				return { valid: false, num: 0 };
			var n = Number(raw);
			return isFinite(n) ? { valid: true, num: n } : { valid: false, num: 0 };
		};
		/*
		 * Cross-field consistency checks.
		 *
		 * Every numeric option below already carries its own range
		 * datatype, so each value is legal in isolation. The gaps were
		 * the combinations: the daemon silently rewrites a contradictory
		 * pair (e.g. autorate min_pct > max_pct becomes min_pct = max_pct)
		 * and the operator never learns that their setting did not take
		 * effect. These validators surface the contradiction instead.
		 */
		var readFormInt = function(section_id, optName, fallback) {
			var fv = s.formvalue(section_id, optName);
			if (fv == null)
				fv = uci.get('sqm-npu', section_id, optName);
			var raw = String(fv == null ? '' : fv).trim();
			if (raw === '')
				return fallback;
			if (!/^-?\d+$/.test(raw))
				return null;
			var n = Number(raw);
			return isFinite(n) ? n : null;
		};
		var crossRevalidating = false;
		/*
		 * Builds a validator for "this option must stay below / above
		 * the sibling option". When the sibling still holds an older
		 * value the pair is re-validated so both sides report.
		 */
		var makePairValidator = function(selfName, otherName, cmp, siblingLabel, gateOpt, gateVals) {
			return function(section_id, value) {
				/*
				 * When the feature that owns this pair is disabled the
				 * sibling still carries its last saved value, so a
				 * cross-field check would fire on stale numbers.
				 * Only validate while the owner is active.
				 */
				if (gateOpt) {
					var gateVal = s.formvalue(section_id, gateOpt);
					if (gateVal == null)
						gateVal = uci.get('sqm-npu', section_id, gateOpt);
					var accept = gateVals || ['1'];
					var allowed = false;
					for (var g = 0; g < accept.length; g++) {
						if (String(gateVal) === String(accept[g])) { allowed = true; break; }
					}
					if (!allowed)
						return true;
				}
				var raw = String(value == null ? '' : value).trim();
				if (raw !== '' && !/^-?\d+$/.test(raw))
					return true;
				var mine = raw === '' ? null : Number(raw);
				if (mine == null || !isFinite(mine))
					return true;
				var other = readFormInt(section_id, otherName, null);
				if (other == null)
					return true;
				var bad = (cmp === 'lt') ? (mine >= other) : (mine <= other);
				if (!bad)
					return true;
				var msg = (cmp === 'lt')
					? _('"%s" must be lower than "%s"; this combination would be silently rewritten by the daemon.').format(
						selfName, siblingLabel)
					: _('"%s" must be higher than "%s"; this combination would be silently rewritten by the daemon.').format(
						selfName, siblingLabel);
				if (!crossRevalidating) {
					var otherOpt = s.getOption(otherName);
					if (otherOpt && typeof otherOpt.triggerValidation === 'function') {
						crossRevalidating = true;
						try {
							otherOpt.triggerValidation(section_id);
						} finally {
							crossRevalidating = false;
						}
					}
				}
				return msg;
			};
		};
		var pcqRevalidating = false;
		var validatePcqPair = function(dir, which) {
			return function(section_id, value) {
				var raw = String(value == null ? '' : value).trim();
				if (raw !== '' && !/^\d+$/.test(raw))
					return true;
				var v = raw === '' ? 0 : Number(raw);
				if (!isFinite(v) || v < 0)
					return true;
				var otherName = (which === 'cir') ? ('pcq_' + dir + '_pir_kbps') : ('pcq_' + dir + '_cir_kbps');
				var otherRes = readPcqFormNumber(section_id, otherName);
				if (!otherRes.valid)
					return true;
				var cir = (which === 'cir') ? v : otherRes.num;
				var pir = (which === 'pir') ? v : otherRes.num;
				var err = true;
				if (pir <= 0 && cir > 0)
					err = _('Peak PIR must be greater than 0 (cannot be 0 when CIR is configured).');
				else if (pir > 0 && cir > pir)
					err = _('Guaranteed CIR cannot exceed Peak PIR.');
				if (err === true && !pcqRevalidating) {
					var otherOpt = s.getOption(otherName);
					if (otherOpt && typeof otherOpt.triggerValidation === 'function') {
						pcqRevalidating = true;
						try {
							otherOpt.triggerValidation(section_id);
						} finally {
							pcqRevalidating = false;
						}
					}
				}
				return err;
			};
		};

		/* --- Tab 1: Basic Setup (Zero Built-in Rules, Dual-Gated Queue Split) --- */
		o = s.taboption('basic', form.Flag, 'enabled', _('Enable SQM'),
			_('When disabled, hardware passes traffic evenly over 8 queues at 4096 B; when enabled, aggregate shaping and host limits apply, and Q0–Q7 queue split activates only when OAF rules (>0) are loaded.'));
		o.rmempty = false;

		o = s.taboption('basic', widgets.DeviceSelect, 'wan_ifname', _('WAN interface'),
			_('Leave empty to auto-detect the active WAN (supports USB NIC / phone tether usb0, eth1, PON pon.<VLAN>, pppoe-wan or @wan alias; USB WAN shapes through NPU 1 Gbps hardware loopback, optical WAN protects GPON T-CONT 0 OMCI and syncs EPON LLID 0).'));
		o.noaliases = false;
		o.optional = true;
		o.rmempty = true;
		o.cfgvalue = function(section_id) {
			var raw = uci.get('sqm-npu', section_id, 'wan_ifname');
			if (!raw) return '';
			var resolved = self.resolveWanAlias(raw);
			return resolved || String(raw);
		};
		o.write = function(section_id, formvalue) {
			var raw = String(formvalue || '').trim();
			var resolved = self.resolveWanAlias(raw);
			if (!resolved || resolved === 'auto') {
				uci.unset('sqm-npu', section_id, 'wan_ifname');
				return;
			}
			uci.set('sqm-npu', section_id, 'wan_ifname', resolved);
		};

		o = s.taboption('basic', form.Value, 'upload', _('Upload limit (kbit/s)'),
			_('Set 90%–95% of measured ISP uplink bandwidth (e.g. 95000 for 100 Mbps; 0 = no aggregate uplink limit).'));
		o.datatype = 'range(0,2500000)';
		o.default = '0';

		o = s.taboption('basic', form.Value, 'download', _('Download limit (kbit/s)'),
			_('Set 92%–96% of measured ISP downlink bandwidth (e.g. 940000 for 1000 Mbps; 0 = no aggregate downlink limit).'));
		o.datatype = 'range(0,2500000)';
		o.default = '0';

		o = s.taboption('basic', form.ListValue, 'profile', _('Traffic priority mode'),
			_('Smart priority activates the Q0–Q7 split once external OAF rules (>0) are loaded; balanced pass-through keeps the rule database intact and forces even 8-queue 4096 B pass-through.'));
		o.value('smart',    _('Smart Queue Priority (recommended: split Q0–Q7 after OAF rules load)'));
		o.value('balanced', _('Balanced Pass-Through (keep rules, force even 8-queue 4096 B)'));
		o.default = 'smart';

		o = s.taboption('basic', form.ListValue, 'ds_bt_mode', _('Downstream BT suppression mode'),
			_('OAF-rule driven only (zero built-in heuristics): acts only when queue split is active on OAF-matched @bt/Q7 and @bulk/Q6 downlink traffic; hardware rate-limit mode requires "Downlink limit > 0" above.'));
		o.value('auto',     _('3-stage Smart Hardware Shaping (recommended: full-speed BT when idle, throttle Q7/Q6 when priority traffic is active)'));
		o.value('police',   _('Constant Hardware Token Bucket (always cap shared Q7 BT / Q6 Bulk traffic proportionally)'));
		o.value('off',      _('Disable Downlink Shared Shaping (rely on hardware Q0–Q7 DWRR weights only)'));
		/* "software" takes the downstream BT rules out of the NPU: it is no
		 * longer offered, only shown (as non-hardware) for configs that have it. */
		if (isDsBtSoftware(uci.get('sqm-npu', 'wan', 'ds_bt_mode')))
			o.value(uci.get('sqm-npu', 'wan', 'ds_bt_mode'), _('[Not hardware] Downstream BT in a CPU software queue (legacy setting, not recommended)'));
		o.default = 'auto';
		self.dsBtOption = o;

		/* --- Tab 2: Autorate --- */
		o = s.taboption('autorate', form.Flag, 'autorate', _('Enable Load-Aware NPU Autorate'),
			_('Dynamically scales UL/DL hardware shapers from NPU USCH/SSCH RED queue depth and ICMP delay deltas; sleeps at zero cost after 5 s idle.'));
		o.default = '0';

		o = s.taboption('autorate', form.Value, 'autorate_reflectors', _('Autorate ping reflectors'));
		o.default = '223.5.5.5 119.29.29.29 114.114.114.114';
		o.depends('autorate', '1');
		/* A malformed reflector list is dropped by the daemon and it then
		 * falls back to the built-in defaults, so the operator's own
		 * probes would silently stop being used. */
		o.validate = function(section_id, value) {
			var v = String(value == null ? '' : value).trim();
			if (!v) return true;
			var parts = v.split(/[\s,;]+/).filter(function(x) { return !!x; });
			if (!parts.length)
				return _('At least one IPv4 address is required for the latency probes.');
			for (var i = 0; i < parts.length; i++) {
				var segs = parts[i].split('.');
				var ok = segs.length === 4;
				for (var k = 0; ok && k < 4; k++)
					ok = /^\d{1,3}$/.test(segs[k]) && Number(segs[k]) <= 255;
				if (!ok)
					return _('Latency probe "%s" is not a valid IPv4 address.').format(parts[i]);
			}
			return true;
		};

		o = s.taboption('autorate', form.Value, 'autorate_inc_ms', _('Safe latency delta ceiling (ms)'));
		o.datatype = 'range(1,100)';
		o.default = '5';
		o.depends('autorate', '1');
		/* The daemon raises the shaper only once the delta reaches dec_ms
		 * and stops at inc_ms. If dec_ms >= inc_ms the two thresholds
		 * collapse and the band disappears without any notice. */
		o.validate = makePairValidator(_('Safe latency delta ceiling (ms)'), 'autorate_dec_ms', 'lt',
			_('Congestion latency delta floor (ms)'), 'autorate');

		o = s.taboption('autorate', form.Value, 'autorate_dec_ms', _('Congestion latency delta floor (ms)'));
		o.datatype = 'range(3,250)';
		o.default = '12';
		o.depends('autorate', '1');
		o.validate = makePairValidator(_('Congestion latency delta floor (ms)'), 'autorate_inc_ms', 'gt',
			_('Safe latency delta ceiling (ms)'), 'autorate');

		o = s.taboption('autorate', form.Value, 'autorate_min_pct', _('Minimum shaper bound (% of base rate)'));
		o.datatype = 'range(15,95)';
		o.default = '35';
		o.depends('autorate', '1');
		o.validate = makePairValidator(_('Minimum shaper bound (%)'), 'autorate_max_pct', 'lt',
			_('Maximum shaper bound (%)'), 'autorate');

		o = s.taboption('autorate', form.Value, 'autorate_max_pct', _('Maximum shaper bound (% of base rate)'));
		o.datatype = 'range(80,120)';
		o.default = '105';
		o.depends('autorate', '1');
		o.validate = makePairValidator(_('Maximum shaper bound (%)'), 'autorate_min_pct', 'gt',
			_('Minimum shaper bound (%)'), 'autorate');

		o = s.taboption('advanced', form.Value, 'q0_cap_percent', _('Q0 control queue safety cap (%)'),
			_('Prevents abnormal Q0 traffic from starving Q1–Q7 when the split is active. Daemon accepts 0–100 (0 = no cap);') +
			_('The accepted range is widened to 0-100 so existing values such as 100 are not treated as invalid.'));
		o.datatype = 'range(0,100)';
		o.default = '25';

		o = s.taboption('advanced', form.Value, 'wan_weights', _('WAN Q0–Q7 DWRR weights'),
			_('8 space-separated integers (1–262143, pushed to hardware only after OAF rules activate the split; otherwise 4096 even quanta).'));
		o.default = '245760 65536 65536 16384 16384 16384 4096 1536';
		o.validate = function(section_id, value) {
			return validateEightInts(value, 1, 262143, 'WAN Q0–Q7 DWRR weights', /[\s,]+/);
		};

		o = s.taboption('advanced', form.Value, 'ds_bt_percent', _('Downstream Q7 BT shared cap (%)'),
			_('Share of downlink bandwidth for the Q7 (@bt/@q7) shared hardware bucket (10–95%, requires "Downlink limit > 0").'));
		o.datatype = 'range(10,95)';
		o.default = '65';
		o.depends('ds_bt_mode', 'auto');
		o.depends('ds_bt_mode', 'police');
		/* Q7 (BT) and Q6 (Bulk) both draw from the same downstream shared
		 * pool. When the BT cap reaches or exceeds the Bulk cap the bulk
		 * traffic is squeezed out first, which is almost never what the
		 * operator intended when they raised one of the two. */
		o.validate = makePairValidator(_('Downstream Q7 BT shared cap (%)'), 'ds_bulk_percent', 'lt',
			_('Downstream Q6 Bulk CDN shared cap (%)'), 'ds_bt_mode', ['auto', 'police']);

		o = s.taboption('advanced', form.Value, 'ds_bulk_percent', _('Downstream Q6 Bulk CDN shared cap (%)'),
			_('Share of downlink bandwidth for the Q6 (@bulk/@q6) bulk-download bucket (20–98%; in 3-stage smart mode only under heavy priority load).'));
		o.datatype = 'range(20,98)';
		o.default = '85';
		o.depends('ds_bt_mode', 'auto');
		o.depends('ds_bt_mode', 'police');
		o.validate = makePairValidator(_('Downstream Q6 Bulk CDN shared cap (%)'), 'ds_bt_percent', 'gt',
			_('Downstream Q7 BT shared cap (%)'), 'ds_bt_mode', ['auto', 'police']);

		o = s.taboption('advanced', form.ListValue, 'trust_dscp', _('LAN DSCP trust policy'),
			_('Off by default for strict zero-built-in rules; when on, LAN client DSCP is consulted only when the split is active and no OAF rule matched (EF/CS6→Q0, CS5/AF4→Q1, CS4/AF3→Q2, AF1→Q6, CS1/LE→Q7).'));
		o.value('0', _('Off (default: OAF rules only)'));
		o.value('1', _('Trust DSCP from whitelisted devices only (add IP/CIDR below)'));
		o.value('2', _('Trust DSCP from all LAN devices (OAF rules always take priority)'));
		o.default = '0';

		/* --- Tab 2: L4S Zero-Loss ECN & Color-Aware H-QoS (v6.1) --- */
		o = s.taboption('hqos', form.ListValue, 'dl_pipe_mode', _('WAN Downstream Shaping Pipeline'),
			_('The PLCR 4095 dedicated downlink root pipe shapes and L4S-marks WAN ingress only, freeing 2.5G LAN ↔ Wi-Fi / NAS line-rate traffic.'));
		o.value('plcr', _('PLCR 4095 Dedicated WAN Downlink Pipe (recommended: full 2.5G LAN speed + L4S ECN)'));
		o.value('ssch', _('Legacy LAN-port SSCH Shaper (compatibility fallback)'));
		o.default = 'plcr';

		o = s.taboption('hqos', form.Flag, 'ecn_ce_mark', _('Enable Hardware Zero-Loss L4S ECN CE Marking'),
			_('When rate is between CIR and PIR (PLCR Yellow), NPU microcode rewrites ECN-capable (ECT0/ECT1) IPv4/IPv6 packets to CE (0b11) in place and updates checksums incrementally for zero-loss congestion signaling.'));
		o.default = '1';
		o.depends('dl_pipe_mode', 'plcr');

		o = s.taboption('hqos', form.Value, 'ecn_cir_pct', _('L4S ECN Marking Threshold CIR (% of Download PIR)'),
			_('Downlink traffic above this committed rate (CIR) enters Yellow and triggers hardware zero-loss ECN CE marking; tail drop occurs only above 100% PIR (Red).'));
		o.datatype = 'range(50,100)';
		o.default = '85';
		o.depends({ dl_pipe_mode: 'plcr', ecn_ce_mark: '1' });

		o = s.taboption('hqos', form.Value, 'pcq_down_cir_kbps', _('Per-Client H-QoS Downlink Guaranteed CIR (kbit/s)'),
			_('Per-client stage-1 color-aware bucket (0x53540000) downlink CIR; must be ≤ PIR (0 = rate-limit by PIR only; the dynamic per-client bucket is disabled only when PIR=0).'));
		o.datatype = 'range(0,10000000)';
		o.default = '0';
		o.validate = validatePcqPair('down', 'cir');

		o = s.taboption('hqos', form.Value, 'pcq_down_pir_kbps', _('Per-Client H-QoS Downlink Peak PIR (kbit/s)'),
			_('Per-client idle-borrow peak downlink PIR (0 disables dynamic per-client downlink limiting; when CIR is set it must be ≥ CIR and > 0).'));
		o.datatype = 'range(0,10000000)';
		o.default = '0';
		o.validate = validatePcqPair('down', 'pir');

		o = s.taboption('hqos', form.Value, 'pcq_up_cir_kbps', _('Per-Client H-QoS Uplink Guaranteed CIR (kbit/s)'),
			_('Per-client stage-1 color-aware uplink CIR (≤ PIR; 0 = equal to uplink PIR).'));
		o.datatype = 'range(0,10000000)';
		o.default = '0';
		o.validate = validatePcqPair('up', 'cir');

		o = s.taboption('hqos', form.Value, 'pcq_up_pir_kbps', _('Per-Client H-QoS Uplink Peak PIR (kbit/s)'),
			_('Per-client peak uplink PIR (0 disables dynamic per-client uplink limiting; when CIR is set it must be ≥ CIR and > 0).'));
		o.datatype = 'range(0,10000000)';
		o.default = '0';
		o.validate = validatePcqPair('up', 'pir');

		o = s.taboption('hqos', form.Value, 'strict_mask', _('Multi-Queue Strict Priority Bitmap (strict_mask)'),
			_('8-bit hardware SP queue mask (0 = all DWRR, 1 = Q0 SP only, 3 = Q0+Q1 SP for voice/EF, 7 = Q0–Q2 real-time priority; 0–255).'));
		o.value('0', _('0 — all Q0–Q7 use DWRR weight scheduling'));
		o.value('1', _('1 (0x01) — Q0 control queue strict priority (SP) only'));
		o.value('3', _('3 (0x03) — Q0 control + Q1 gaming/VoIP strict priority (SP)'));
		o.value('7', _('7 (0x07) — Q0–Q2 real-time/meeting strict priority (SP)'));
		o.datatype = 'range(0,255)';
		o.default = '0';
		o.optional = false;
		o.rmempty = false;
		o.cfgvalue = function(section_id) {
			var sm = uci.get('sqm-npu', section_id, 'strict_mask');
			var raw = sm == null ? '' : String(sm).trim();
			var parsed = 0;
			if (/^(?:0x[0-9a-fA-F]{1,2}|[0-9]{1,3})$/.test(raw)) {
				var v = parseInt(raw, (raw.indexOf('0x') === 0 || raw.indexOf('0X') === 0) ? 16 : 10);
				if (!isNaN(v) && v >= 0 && v <= 255)
					parsed = v;
			}
			if (parsed > 0)
				return String(parsed);
			return uci.get('sqm-npu', section_id, 'strict_q0') === '1' ? '1' : '0';
		};
		o.write = function(section_id, formvalue) {
			var v = String(formvalue == null ? '' : formvalue).trim();
			if (v === '')
				v = '0';
			uci.set('sqm-npu', section_id, 'strict_mask', v);
			uci.unset('sqm-npu', section_id, 'strict_q0');
		};

		o = s.taboption('hqos', form.Value, 'wan_q_caps_pct', _('Per-Queue Uplink Shaper Caps Q0–Q7 (% CSV)'),
			_('Optional: 8 space-separated percentages (0–100, e.g. "25 40 0 0 0 0 80 50") capping each WAN uplink queue Q0–Q7 (0 = unlimited; leave empty to use only the Q0 cap in Advanced).'));
		o.optional = true;
		o.validate = function(section_id, value) {
			var v = String(value || '').trim();
			if (!v) return true;
			var parts = v.split(/[\s,;]+/);
			if (parts.length > 8) return _('At most 8 queue percentage values (Q0–Q7) are allowed.');
			for (var i = 0; i < parts.length; i++) {
				if (!/^\d+$/.test(parts[i]) || Number(parts[i]) > 100)
					return _('Each queue cap percentage must be an integer between 0 and 100.');
			}
			return true;
		};

		o = s.taboption('hqos', form.Flag, 'pon_secsch_enable', _('Enable PON Stage-2 T-CONT SECSCH Scheduler'),
			_('Applies only with GPON/XG-PON/XGS-PON/10G-EPON optical WAN (ignored for Ethernet/USB WAN); enables hardware 0x28340 stage-2 SP+WRR optical scheduling.'));
		o.default = '0';

		o = s.taboption('hqos', form.Value, 'pon_sp_qmask', _('PON SECSCH SP Queue Mask'),
			_('Optical stage-2 SP queue bitmap (e.g. 0x03 = Q0+Q1 strict priority in the T-CONT, the rest fall into orthogonal WRR groups).'));
		o.value('0x01', _('0x01 — Q0 strict priority only'));
		o.value('0x03', _('0x03 — Q0 + Q1 strict priority (recommended)'));
		o.value('0x07', _('0x07 — Q0–Q2 strict priority'));
		o.default = '0x03';
		o.depends('pon_secsch_enable', '1');
		/* The daemon parses this mask with strtoul(); a malformed value
		 * ends up as 0 and silently turns the PON stage-2 scheduler into
		 * plain WRR without telling the operator. */
		o.validate = function(section_id, value) {
			var v = String(value == null ? '' : value).trim();
			if (!v) return true;
			var n;
			if (/^0[xX][0-9a-fA-F]+$/.test(v))
				n = parseInt(v, 16);
			else if (/^\d+$/.test(v))
				n = parseInt(v, 10);
			else
				return _('PON SECSCH SP queue mask must be a hexadecimal value (for example 0x03).');
			if (!isFinite(n) || n < 0 || n > 255)
				return _('PON SECSCH SP queue mask must be between 0x00 and 0xFF.');
			return true;
		};

		o = s.taboption('hqos', form.Value, 'pon_wrr_weights', _('PON SECSCH WRR Weights (Q0–Q7)'),
			_('8 space-separated integers (0–127; queues in the SP mask are forced to 0, non-SP queues get at least 1).'));
		o.default = '0 0 64 32 16 16 8 4';
		o.depends('pon_secsch_enable', '1');
		o.validate = function(section_id, value) {
			return validateEightInts(value, 0, 127, 'PON SECSCH WRR weights', /[\s,;]+/);
		};

		o = s.taboption('advanced', form.Flag, 'wash_dscp_up', _('Hardware Egress DSCP Wash (WAN Upload → CS0)'),
			_('Clears the upper 6 DSCP bits to CS0 in NPU 12-point 6-bit microcode at zero cost, preserving the lower 2 ECN (ECT/CE) bits losslessly.'));
		o.default = '0';

		o = s.taboption('advanced', form.Flag, 'wash_dscp_down', _('Hardware Ingress DSCP Wash (WAN Download → CS0)'),
			_('Clears the upper 6 DSCP bits to CS0 on downlink in NPU 12-point 6-bit microcode at zero cost, preventing dirty DSCP from disturbing Wi-Fi WMM while preserving L4S ECN CE marks.'));
		o.default = '0';

		o = s.taboption('advanced', form.Flag, 'enable_oaf_db', _('Enable External Compiled Rule Database (/etc/sqm-npu/oaf.db)'),
			_('If an external ZOAF v2/v3 rule database (/etc/sqm-npu/oaf.db) is uploaded, it loads automatically when enabled (v3 can include an app icon pack).'));
		o.default = '1';

		o = s.taboption('advanced', form.Flag, 'enable_custom_oaf', _('Enable Custom Text Rules (/etc/sqm-npu/custom_oaf.cfg)'),
			_('Loads custom rules from App Rules (app IDs 1–49999).'));
		o.default = '1';

		o = s.taboption('advanced', form.Flag, 'enable_dns_sets', _('Enable dynamic dnsmasq nftset acceleration'),
			_('When the queue split is active, domain OAF rules are synced to dnsmasq nftset for first-packet classification.'));
		o.default = '1';

		o = s.taboption('advanced', form.DynamicList, 'whitelist_ip', _('Whitelisted LAN IP / CIDR'));
		o.datatype = 'or(ip4addr,cidr4,ip6addr,cidr6)';
		o.optional = true;

		o = s.taboption('advanced', form.Flag, 'history_enabled', _('Enable low-wear daily behavior history'),
			_('Archives client behavior daily in sparse binary format (.zbh, ~2–5 KB/day) surviving reboots; by default flushes every 6 h (increment ≥64 KB), at 23:59 day rollover and on shutdown.'));
		o.default = '1';

		o = s.taboption('advanced', form.ListValue, 'history_flush_min', _('Behavior history NAND flush interval'),
			_('Scheduled flush triggers only when new traffic reaches 64 KB; idle routers write no flash.'));
		o.value('0',    _('Only at 23:59 rollover and shutdown (lowest flash wear)'));
		o.value('60',   _('Every 1 hour (write only if increment ≥64 KB)'));
		o.value('180',  _('Every 3 hours (write only if increment ≥64 KB)'));
		o.value('360',  _('Every 6 hours (recommended, ~0.15 erase-cycles/year)'));
		o.value('720',  _('Every 12 hours (write only if increment ≥64 KB)'));
		o.value('1440', _('Every 24 hours'));
		o.default = '360';
		o.depends('history_enabled', '1');

		o = s.taboption('advanced', form.Value, 'history_retain_days', _('Behavior history retention (days)'),
			_('Archives older than the retention period are cleaned automatically; you can also clean any date range manually in Client Behavior.'));
		o.datatype = 'range(1,365)';
		o.default = '30';
		o.depends('history_enabled', '1');

		return m.render().then(function(mapNode) {
			self.mapWrap = E('div', {
				'class': 'zsqm-overview-map-wrap',
				'style': self.activePanel === 'config' ? '' : 'display:none;'
			}, [mapNode]);
			if (typeof requestAnimationFrame === 'function')
				requestAnimationFrame(function() { self.syncMapVisibility(); });
			return E('div', {}, [styleEl, self.dashRoot, self.mapWrap]);
		});
	},

	/* Asked before anything is staged: a cancelled save leaves no pending
	 * change behind that the header "Apply" could still push out. */
	confirmDsBtMode: function() {
		var opt = this.dsBtOption, v;

		try {
			v = (opt && typeof opt.formvalue === 'function') ? opt.formvalue('wan') : null;
		} catch (e) {
			v = null;
		}
		if (v == null)
			v = uci.get('sqm-npu', 'wan', 'ds_bt_mode');
		if (!isDsBtSoftware(v))
			return Promise.resolve(true);

		return new Promise(function(resolve) {
			ui.showModal(_('Confirm software queue'), [
				E('p', {}, [_('Downstream BT suppression is set to the software queue: downstream BT traffic leaves the NPU and is shaped by the CPU. Keep this non-hardware setting?')]),
				E('div', { 'class': 'right' }, [
					E('button', {
						'type': 'button',
						'class': 'btn',
						'click': function() {
							ui.hideModal();
							resolve(false);
						}
					}, [_('Cancel')]),
					' ',
					E('button', {
						'type': 'button',
						'class': 'btn cbi-button-action',
						'click': function() {
							ui.hideModal();
							resolve(true);
						}
					}, [_('Keep software queue')])
				])
			], 'cbi-modal');
		});
	},

	handleSave: function(ev) {
		var self = this;
		return this.confirmDsBtMode().then(function(ok) {
			if (!ok) {
				var err = new Error(_('Not applied: choose a hardware downstream BT mode first.'));
				err.dsBtCancelled = true;
				return Promise.reject(err);
			}
			return self.super('handleSave', [ev]);
		});
	},

	handleSaveApply: function(ev, mode) {
		var self = this;
		if (self.isReadOnly()) {
			self.setFeedback('warn', _('This account is read-only'), _('Failed to save and apply SQM configuration.'));
			self.refreshActiveView(true);
			return Promise.resolve();
		}
		self.busyCount++;
		self.setFeedback('info', _('Saving and applying NPU configuration…'), _('Validating, writing UCI, pushing to hardware, then reading state back.'));
		self.refreshActiveView(true);
		var done = function(level, title, detail) {
			self.busyCount = Math.max(0, self.busyCount - 1);
			self.setFeedback(level, title, detail);
			self.refreshActiveView(true);
		};
		return this.handleSave(ev).then(function() {
			self.weightDraft = null;
			if (uci.get('sqm-npu', 'wan', 'oaf_mode') != null)
				uci.unset('sqm-npu', 'wan', 'oaf_mode');
			if (uci.get('sqm-npu', 'wan', 'enable_oaf_sigs') != null)
				uci.unset('sqm-npu', 'wan', 'enable_oaf_sigs');
			return self.commitSqmUci();
		}).then(function() {
			return fs.exec('/usr/sbin/sqm-npu-ctl', self.withSession(['apply']));
		}).then(function(res) {
			if (res && res.code !== 0) {
				var msg = (res.stderr || res.stdout || '').trim() || ('code ' + res.code);
				ui.addNotification(null, E('p', {},
					[_('Configuration saved, but applying hardware shaping returned an error:') + msg]), 'warning');
				self.busyCount = Math.max(0, self.busyCount - 1);
				self.setFeedback('warn', _('Configuration saved, but applying hardware shaping returned an error'), msg);
			} else {
				ui.addTimeLimitedNotification(null, E('p', {}, [_('NPU hardware shaping configuration saved and applied.')]), 3000, 'notice');
				self.busyCount = Math.max(0, self.busyCount - 1);
				self.setFeedback('ok', _('NPU hardware shaping configuration saved and applied'), '');
			}
			return self.fetchPanelData();
		}).catch(function(err) {
			if (err && err.dsBtCancelled) {
				ui.addNotification(null, E('p', {}, [err.message]), 'warning');
				done('warn', _('Not applied: select a hardware downlink BT mode first'), err.message || '');
				return;
			}
			var msg = (err && err.message ? err.message : String(err));
			ui.addNotification(null, E('p', {},
				[_('Failed to save or apply configuration:') + msg]), 'danger');
			done('danger', _('Failed to save or apply configuration'), msg);
		});
	}
}));
