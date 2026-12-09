#!/usr/bin/env python3
"""Override icons for well-known apps using their official domains.

The OAF rule's first domain is often a CDN/analytics host, and many Chinese
sites do not answer a plain favicon.ico probe, so those apps end up with a
letter tile or, worse, the wrong logo.  This table maps a brand to its
official domain; the fetched icon replaces whatever is in the cache.

Usage: python override-brands.py [--proxy URL] [--socks URL] [--out DIR]
"""
import argparse
import io
import json
import os
import socket
import subprocess
import sys
import urllib.parse
import urllib.request

from PIL import Image, ImageChops, ImageStat

ICONS = r"E:\openwrt\_diag\icons"

# brand name fragment -> official domain
BRANDS = {
    "微信": "weixin.qq.com",
    "QQ音乐": "y.qq.com",
    "QQ": "qq.com",
    "淘宝": "taobao.com",
    "天猫": "tmall.com",
    "闲鱼": "2.taobao.com",
    "京东": "jd.com",
    "支付宝": "alipay.com",
    "抖音": "douyin.com",
    "快手": "kuaishou.com",
    "哔哩哔哩": "bilibili.com",
    "腾讯视频": "v.qq.com",
    "爱奇艺": "iqiyi.com",
    "优酷": "youku.com",
    "芒果TV": "mgtv.com",
    "网易云音乐": "music.163.com",
    "酷狗音乐": "kugou.com",
    "酷我音乐": "kuwo.cn",
    "小红书": "xiaohongshu.com",
    "知乎": "zhihu.com",
    "微博": "weibo.com",
    "百度": "baidu.com",
    "高德地图": "amap.com",
    "美团": "meituan.com",
    "饿了么": "ele.me",
    "拼多多": "pinduoduo.com",
    "王者荣耀": "pvp.qq.com",
    "原神": "ys.mihoyo.com",
    "钉钉": "dingtalk.com",
    "企业微信": "work.weixin.qq.com",
    "夸克": "quark.cn",
    "迅雷": "xunlei.com",
    "百度网盘": "pan.baidu.com",
    "阿里云盘": "aliyundrive.com",
    "斗鱼": "douyu.com",
    "虎牙": "huya.com",
    "豆瓣": "douban.com",
    "大众点评": "dianping.com",
    "携程": "ctrip.com",
    "12306": "12306.cn",
    "中国银行": "boc.cn",
    "招商银行": "cmbchina.com",
    "58同城": "58.com",
    "汽车之家": "autohome.com.cn",
    "起点": "qidian.com",
    "番茄小说": "fanqienovel.com",
    "作业帮": "zuoyebang.com",
    "腾讯会议": "meeting.tencent.com",
    "飞书": "feishu.cn",
    "WPS": "wps.cn",
    "网易新闻": "news.163.com",
    "搜狐": "sohu.com",
    "新浪": "sina.com.cn",
    "虎扑": "hupu.com",
    "懂车帝": "dongchedi.com",
    "得物": "dewu.com",
    "唯品会": "vip.com",
    "苏宁": "suning.com",
    "YouTube": "youtube.com",
    "Netflix": "netflix.com",
    "Spotify": "spotify.com",
    "Steam": "steampowered.com",
    "Discord": "discord.com",
    "Telegram": "telegram.org",
    "WhatsApp": "whatsapp.com",
    "Twitter": "x.com",
    "Instagram": "instagram.com",
    "Facebook": "facebook.com",
    "GitHub": "github.com",
    "Google": "google.com",
    "Apple": "apple.com",
    "微软": "microsoft.com",
    "Amazon": "amazon.com",
    "Twitch": "twitch.tv",
    "Zoom": "zoom.us",
    "Slack": "slack.com",
    "Notion": "notion.so",
    "Figma": "figma.com",
}



# --- extended brand table (name fragment -> official domain) ---
EXTRA = {'陌陌': 'immomo.com', 'Soul': 'soulapp.cn', '探探': 'tantanapp.com', '伊对': 'yidui.cn', '花椒直播': 'huajiao.com', '西瓜视频': 'ixigua.com', '搜狐视频': 'tv.sohu.com', '人人视频': 'rr.tv', '最右': 'zuiyou.com', '风行视频': 'fun.tv', '今日头条': 'toutiao.com', '梨视频': 'pearvideo.com', 'Acfun': 'acfun.cn', 'Tiktok': 'tiktok.com', 'Youtube': 'youtube.com', '视频号': 'channels.weixin.qq.com', '华数TV': 'www.wasu.cn', '江苏卫视': 'jstv.com', '安徽电视台': 'ahtv.cn', '酷6网': 'ku6.com', '酷狗直播': 'kugou.com', '蘑菇街': 'mogujie.com', '朴朴超市': 'pupumall.com', '小米有品': 'youpin.mi.com', '微店': 'weidian.com', '折800': 'zhe800.com', '转转': 'zhuanzhuan.com', '网易严选': 'you.163.com', '识货': 'shihuo.cn', '考拉海购': 'kaola.com', '国美': 'gome.com.cn', '亚马逊': 'amazon.cn', '抖音商城': 'douyin.com', '大麦': 'damai.cn', '途虎养车': 'tuhu.cn', '世纪佳缘': 'jiayuan.com', 'Keep': 'gotokeep.com', '前程无忧': '51job.com', '智联招聘': 'zhaopin.com', '猎聘': 'liepin.com', '赶集网': 'ganji.com', '领英': 'linkedin.com', '大街网': 'dajie.com', '百家号': 'baijiahao.baidu.com', '腾讯智影': 'zenvideo.qq.com', 'TeamViewer': 'teamviewer.com', '坚果云': 'jianguoyun.com', 'vivo商店': 'vivo.com.cn', '华为应用市场': 'appgallery.huawei.com', '应用宝': 'sj.qq.com', '小米应用商店': 'app.mi.com', 'OPPO应用商店': 'oppo.com', '360安全卫士': '360.cn', '鲁大师': 'ludashi.com', '天翼云盘': 'cloud.189.cn', '移动云盘': 'yun.139.com', 'WiFi万能钥匙': 'wifi.com', '米家': 'mi.com', '小爱音箱': 'mi.com', 'WeGame下载器': 'wegame.qq.com', '天涯社区': 'tianya.cn', '驴妈妈': 'lvmama.com', '猫扑': 'mop.com', '全景网': 'www.p5w.net', 'Reddit': 'reddit.com', '学而思': 'xueersi.com', '猿辅导': 'yuanfudao.com', '农业银行': 'abchina.com', '邮政储蓄': 'psbc.com', '兴业银行': 'cib.com.cn', '浦发银行': 'spdb.com.cn', '中信银行': 'citicbank.com', '人民银行': 'pbc.gov.cn', '北京银行': 'bankofbeijing.com.cn', '银联在线': 'unionpay.com', '广发银行': 'cgbchina.com.cn', '光大银行': 'cebbank.com', '民生银行': 'cmbc.com.cn', '中金在线': 'cnfol.com', '招商证券': 'cmschina.com', '宁波银行': 'nbcb.com.cn', '和平精英': 'gp.qq.com', '荒野行动': 'hy.163.com', '梦幻西游': 'xyq.163.com', '明日之后': 'mrzh.163.com', 'QQ飞车': 'speed.qq.com', '跑跑卡丁车': 'kart.qq.com', '率土之滨': 'stzb.163.com', '第五人格': 'id5.163.com', '我的世界': 'mc.163.com', '皇室战争': 'clashroyale.com', '炉石传说': 'playhearthstone.com', '阴阳师': 'yys.163.com', '小森生活': 'xxsh.163.com', '使命召唤': 'codm.qq.com', '欢乐麻将': 'majiang.qq.com', '天涯明月刀': 'wuxia.qq.com', '英雄联盟手游': 'lolm.qq.com', '金铲铲之战': 'jcc.qq.com', '一梦江湖': 'yimeng.163.com', '神都夜行录': 'sd.163.com', '镇魔曲': 'zmq.163.com', '倩女幽魂': 'qnm.163.com', '崩坏3': 'bh3.mihoyo.com', '哈利波特': 'hp.163.com', '光遇': 'sky.163.com', '地下城与勇士': 'dnf.qq.com', 'QQ炫舞': 'x5.qq.com', '暗区突围': 'aqtw.qq.com', '实况足球': 'pes.163.com', '无畏契约': 'valorant.qq.com', '永劫无间': 'yjwujian.cn', '蛋仔派对': 'party.163.com', '天龙八部': 'tlbb.qq.com', '穿越火线': 'cf.qq.com', '火影忍者': 'naruto.qq.com', '英雄联盟': 'lol.qq.com', 'QQ': 'qq.com'}
BRANDS.update(EXTRA)

class Fetch:
    def __init__(self, proxy, socks, timeout=5):
        self.socks, self.timeout = socks, timeout
        handler = urllib.request.ProxyHandler(
            {"http": proxy, "https": proxy} if proxy else {})
        self.opener = urllib.request.build_opener(handler)

    def get(self, url):
        if self.socks:
            try:
                out = subprocess.run(["curl.exe", "-x", self.socks, "-sL",
                                      "--max-time", str(self.timeout), url],
                                     capture_output=True, timeout=self.timeout + 2).stdout
                if len(out) >= 64:
                    return out
            except Exception:
                pass
        try:
            req = urllib.request.Request(url, headers={
                "User-Agent": "Mozilla/5.0", "Accept": "image/*,*/*"})
            with self.opener.open(req, timeout=self.timeout) as r:
                return r.read(262144)
        except Exception:
            return None

    def image(self, url):
        raw = self.get(url)
        if not raw or len(raw) < 64:
            return None
        try:
            im = Image.open(io.BytesIO(raw))
            im.load()
            return im.convert("RGBA")
        except Exception:
            return None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--proxy", default=os.environ.get("ICON_PROXY", ""))
    ap.add_argument("--socks", default=os.environ.get("ICON_SOCKS", ""))
    ap.add_argument("--out", default=ICONS)
    args = ap.parse_args()

    meta = json.load(open(os.path.join(args.out, "apps.json"), encoding="utf-8"))
    names = json.load(open(os.path.join(args.out, "apps-names.json"), encoding="utf-8"))
    raw = os.path.join(args.out, "raw")
    socket.setdefaulttimeout(6)
    fx = Fetch(args.proxy, args.socks)

    defaults = []
    for url in ("https://www.google.com/s2/favicons?sz=64&domain=nonexistent-icon-probe.invalid",
                "https://api.iowen.cn/favicon/nonexistent-icon-probe.invalid.png"):
        im = fx.image(url)
        if im is not None:
            defaults.append(im.resize((16, 16), Image.LANCZOS))

    def is_default(im):
        a = im.convert("RGBA").resize((16, 16), Image.LANCZOS)
        return any(sum(ImageStat.Stat(ImageChops.difference(a, r)).mean) / 4.0 < 4.0
                   for r in defaults)

    def pick(brand):
        best = None
        for aid, nm in names.items():
            short = nm.split("·")[-1].strip()
            if brand == short:
                return aid, nm
            if brand in nm:
                score = 1 if short.startswith(brand) else 2
                if best is None or score < best[0]:
                    best = (score, aid, nm)
        return (best[1], best[2]) if best else (None, None)

    hit = miss = 0
    for brand, domain in BRANDS.items():
        aid, nm = pick(brand)
        if not aid:
            continue
        im = None
        for scheme in ("https", "http"):
            for path in ("/favicon.ico", "/apple-touch-icon.png"):
                im = fx.image("%s://%s%s" % (scheme, domain, path))
                if im is not None:
                    break
            if im is not None:
                break
        if im is None:
            im = fx.image("https://www.google.com/s2/favicons?sz=64&domain=" + domain)
        if im is None or is_default(im):
            miss += 1
            continue
        im.save(os.path.join(raw, "%s.png" % aid))
        hit += 1
    print("brand overrides applied: %d, failed: %d" % (hit, miss))


if __name__ == "__main__":
    sys.exit(main())
