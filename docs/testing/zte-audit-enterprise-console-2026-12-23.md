# zte-audit 企业级运维控制台前端重构说明（2026-12-23）

- 真机：STAR SG350H / ZX279133，固件含 PR #446、#487 及本次控制台重构
- 编译：`env -i PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin HOME=/home/moe make -j12 V=s`，sysupgrade 刷入
- 分支：`feat/zte-audit-enterprise-console`（基于 `upstream/next` `e715f825e0`）
- 变更范围：纯前端展示层 + 后端新增 1 个可选 report 维度，**未改动任何既有 RPC 语义与统计口径**

## 1. 目标与边界

参考企业级安全设备运维控制台的可视化语言，重做 zte-audit 的信息架构与视觉表现。

**保留**：既有全部 RPC（`status / list / summary / clients / domains / rules / logs / export / metrics / inventory / admission / report / clear / reload`）、既有统计口径、既有明细工作台的 7 个页签功能。  
**变更**：页面外壳与信息架构、模块化视图、图表与表格的视觉表达、筛选与下钻的交互方式。  
**新增**：后端 report 第 9 维度 `app`（应用分类聚合），前端「排行分析」新增「应用分类」口径。

## 2. 信息架构

```
┌──────────────────────────────────────────────────────────────┐
│ 深蓝 sticky 指挥条                                            │
│ 状态灯 │ 设备 / 站点 / 内存 / 唯一域名 │ 时钟                 │
│ 自动刷新 │ 刷新 │ 导出 │ 停用审计                            │
│ 全局筛选：统计窗口 / 记录范围 / 协议 / 动作 / 关键字 / 终端 MAC │
├────────────┬─────────────────────────────────────────────────┤
│ 左侧模块栏  │  模块标题 + 说明                                  │
│ 监控        │  ┌────────────┐ ┌────────────┐                 │
│  总览仪表盘 │  │  KPI 磁贴  │ │  KPI 磁贴  │                 │
│  流量与趋势 │  └────────────┘ └────────────┘                 │
│  排行分析   │  ┌────────────────────────────┐                 │
│ 安全        │  │  趋势 / 环图 / 排行 / 表格  │                 │
│  事件与告警 │  └────────────────────────────┘                 │
│  策略与审计 │                                                 │
│ 运维        │                                                 │
│  设备状态   │                                                 │
│ 明细工作台  │                                                 │
│  实时行为流 │                                                 │
│  终端画像…  │                                                 │
└────────────┴─────────────────────────────────────────────────┘
```

### 六大模块

| 模块    | 关键内容                                                        |
| ----- | ----------------------------------------------------------- |
| 总览仪表盘 | 7 张卡：KPI 磁贴带、协议趋势（面积/柱状可切）、协议构成环图、风险等级分布、引擎健康灯组、热门域名排行、终端排行 |
| 流量与趋势 | 协议活动时间序列（累计/窗口对比切换）、协议构成、动作与阻断、时间桶明细表                       |
| 排行分析  | 5 维分段切换：终端 / 域名资产 / 应用分类 / 端口 / 协议，含「累计 vs 窗口」口径标注          |
| 事件与告警 | 风险等级卡组（严重/高危/中危/低危/引擎告警）、引擎告警表、规则命中事件表、策略阻断明细、准入与资产状态       |
| 策略与审计 | 策略命中矩阵、策略统计、审计日志（全部/运行追踪/操作审计）、证据导出                         |
| 设备状态  | 采集引擎、存储缓冲、NPU 硬卸载、外发链路、设备能力五卡                               |

### 明细工作台（保留既有 7 页签）

实时行为流 / 终端行为画像 / 热门域名排行 / 合规报表 / 终端准入 / 规则与告警 / 引擎设置。

## 3. 后端新增：report 第 9 维度 `app`

`package/zte/zte-audit/src/zte_auditd.c`：

- `zaudit_report_dim_name()` / `zaudit_report_dim_parse()` 增加 `"app"`。
- report 聚合新增 `case 8:`，key 保持结构化 `"cat:<cat_id>/app:<app_id>"`，由前端解析为可读名称。

口径未变：仍扫描同一 `g_hist` 环形历史、同一 `window` 参数、同一 `zaudit_rep_add()` 聚合路径，仅新增一种 key 生成方式。`cat_id` / `app_id` 取自 SQM 内核记录（`sqm_cat_id` / `sqm_app_id`），与 `list` RPC 中已有字段一致。

前端解析：`SQM_CAT_NAMES`（12 个 SQM 分类）+ `parseSqmApps()` 得到的应用 ID → 名称表，组合显示为「应用名 · 分类名」。

## 4. 实现要点与踩坑

### 4.1 LuCI 资源模块必须导出类

`luci-static/resources/luci.js` 的 `compileClass()` 用 `Class.isSubclass(_class)` 校验，资源模块导出普通对象会报  
`"zte-audit.console" factory yields invalid constructor`。因此 `console.js` 顶部 `'require baseclass';`，  
结尾 `return baseclass.extend({...})`。

### 4.2 LuCI 约定使用裸事件名

自研的 `E()` DOM helper 只识别 `on*` 前缀时，导航点击与命令条筛选全部失效。LuCI 约定是  
`click` / `change` / `keydown` 等**裸事件名**，因此维护 `DOM_EVENTS` 白名单。

### 4.3 主题对裸语义标签的全局污染

`luci-theme-design` 的 `style.css` 含 `header, .main { width:100%; position:absolute }` 与  
`header { position: fixed; z-index:101; height:55px }`，作用在**裸 `<header>` 标签**上。  
控制台的卡片头与模块栏一律使用 `<div>` 而非 `<header>` / `<nav>`，并显式 `.zac-card-head { position: static; }`。

### 4.4 Grid 溢出链

grid item 的 `min-width: auto` 会按 min-content 撑破 `minmax(0, 1fr)` 轨道。逐级补  
`min-width: 0`（`.zac-body > *` / `.zac-grid > *` / `.zac-span-2` / `.zac-card` / `.zac-card-body` / `.zac-stage`）。

### 4.5 report 行数组字段名是 `table`

report RPC 返回的字段 `rows` 是 u32 计数，行数组在 `table` 字段。误用 `rep.rows` 会得到  
`repRows.map is not a function`。

### 4.6 筛选控件的 flex 主轴

基础 CSS `.zaudit-root input[type="text"] { flex: 1 1 200px; }` 在**列向** flex 容器（`.zac-filter`）中作用于纵向主轴，  
导致输入框被拉成 200px 高。控制台侧用 `.zac-shell .zac-filter select/input { flex: 0 0 auto; height: 28px !important; }` 覆盖。

### 4.7 响应式断点

- **1600 / 1280**：两栏控制台 + 2 列 KPI 带。
- **1080**：保持两栏但导航栏收窄至 164px，卡片网格转单列。  
  *（初版在 1080 就把导航折成横向条，导致「明细工作台」标题被压成竖排单字，且整条导航溢出视口 72px；  
  根因是 `.zac-nav-group-title` 缺少 `white-space: nowrap`，flex 将其压到 min-content 宽度，CJK 逐字换行。）*
- **720**：LuCI 主题自身侧栏折叠，控制台转单栏 + 横向可滚动模块条。

### 4.8 按需拉取

`fetchLive()` 改为按模块/页签按需请求（`consoleNeeds()`），不再每次轮询拉全量 RPC，  
降低守护进程在高频看板下的 CPU 与 JSON 传输开销。轮询策略也改为仅在「明细工作台」页签持续刷新。

## 5. 风险等级派生

风险等级**严格由既有字段派生**，不新增判定逻辑、不改变口径：

```js
function recordRisk(rec) {
    if (String(rec && rec.action || '') === 'SQM_BLOCK') return 'critical';
    return 'info';
}
function severityRisk(sev) {
    if (sev === 'alert') return 'critical';
    if (sev === 'warn')  return 'high';
    if (sev === 'info')  return 'low';
    return 'info';
}
```

五档：严重 / 高 / 中 / 低 / 提示，分别对应 `is-critical` / `is-high` / `is-medium` / `is-low` / `is-info`。

## 6. 交互能力

| 能力   | 实现                                                            |
| ---- | ------------------------------------------------------------- |
| 全局筛选 | 统计窗口 / 记录范围 / 协议 / 动作 / 关键字 / 终端 MAC，命令条统一下发，驱动 `list` RPC 参数 |
| 下钻   | 排行项 → 实时行为流（带筛选）；KPI 磁贴 → 对应视图或协议筛选；等级卡 → 对应事件视图；动作对比条 → 阻断明细 |
| 状态高亮 | 引擎健康灯组（绿/橙/红）、准入状态、风险徽标、协议徽标                                  |
| 口径标注 | 排行维度显式标注「累计」或「窗口」，避免与窗口统计混淆                                   |

## 7. 真机验证

真机：STAR SG350H / ZX279133，固件 `r39014-e715f825e0`（本次 sysupgrade 刷入，含控制台重构与 `app` 维度）。

### 7.1 模块与页签遍历（Playwright，Chromium headless，1600×1100）

```
nav items: ['总览仪表盘', '流量与趋势', '排行分析', '事件与告警', '策略与审计', '设备状态',
            '实时行为流', '终端行为画像(1)', '热门域名排行', '合规报表', '终端准入',
            '规则与告警(362)', '引擎设置']
dashboard   cards=7  rows=0    title=总览仪表盘
traffic     cards=5  rows=64   title=流量与趋势
ranking     cards=2  rows=1    title=排行分析
events      cards=4  rows=5    title=事件与告警
policy      cards=4  rows=17   title=策略与审计
device      cards=5  rows=0    title=设备状态
rank dim 应用分类 rows=1 / 端口 rows=3 / 协议 rows=3 / 域名资产 rows=37 / 终端 rows=1
workspace stream / clients / domains / report / admission / rules / settings 全部 ok
drill-down ok, module now: 实时行为流
```

控制台错误仅剩 2 条既有问题（与本改动无关）：`403 Forbidden` 资源请求、`uci/get` 的 `-32002 Access denied`。

### 7.2 后端 `app` 维度

```
ubus call zte.audit report '{"dim":"app","window":3600}'
  dimension = app
  rows      = 1
  table     = [{"key":"cat:0/app:0","records":49,"hits":122,"blocks":0}]
ubus call zte.audit report '{"dim":"proto","window":3600}'
  dimension = proto  rows = 3        # 既有维度无回归
```

`cat_id` / `app_id` 为 0 是**预期行为**：`/etc/sqm-npu/oaf.db` 采用「零内置」架构，应用特征库由用户上传，  
固件不内置第三方特征资产（`conffiles` 中声明该路径仅为保留用户上传的库不被 sysupgrade 清除）。  
未上传特征库时 `cat_id`/`app_id` 恒为 0，前端显示「未识别分类」。

为验证非零 id 的解析路径，直接在真机页面内加载**已发布**的 `zte-audit.console` 模块并调用 `appKeyLabel()`：

```
key              actual                   expected                 result
cat:4/app:103    腾讯视频 · 影音流媒        腾讯视频 · 影音流媒        OK
cat:6/app:0      网页资讯                 网页资讯                 OK
cat:0/app:101    微信                     微信                     OK
cat:0/app:0      未识别分类                未识别分类                OK
cat:12/app:105   百度网盘 · 系统控制       百度网盘 · 系统控制       OK
bogus-key        bogus-key                bogus-key                OK
cat:x/app:y      cat:x/app:y              cat:x/app:y              OK
```

### 7.3 响应式与暗色主题

对 1600 / 1280 / 1080 / 720 四档宽度 × 明暗双主题，遍历总览、流量、排行、事件四个模块，  
以「文档级横向滚动宽度 = 视口宽度」「无元素超出视口右边界」「无 `overflow-x:visible` 的裁剪元素」为判据：

| 宽度       | 溢出元素 | 裁剪元素 | 结论 |
| -------- | ---- | ---- | -- |
| 1600     | 0    | 0    | 通过 |
| 1280     | 0    | 0    | 通过 |
| 1080     | 0    | 0    | 通过 |
| 720      | 0    | 0    | 通过 |
| 1600（暗色） | 0    | 0    | 通过 |

暗色主题同时覆盖 `:root[data-darkmode="true"]`、`:root[data-design-dark="true"]` 与  
`@media (prefers-color-scheme: dark)` 三条路径。

**本轮修复的缺陷**：初版在 ≤1080 即把左侧模块栏折成横向条，导致「明细工作台」标题被 flex 压到  
min-content 宽度而逐字竖排（`明/细/工/作/台`），同时整条导航超出视口 72px。  
根因是 `.zac-nav-group-title` 缺少 `white-space: nowrap`。  
修复：① 分组标题加 `white-space: nowrap`；② 1080 断点改为「保持两栏 + 导航栏收窄至 164px」，  
横向滚动条仅在 ≤720 使用（此时 LuCI 主题自身侧栏已折叠，控制台转单栏）。

### 7.4 打包一致性

固件内置的 `console.css`（构建时压缩为 24 770 字节）已确认包含全部响应式修复：

```css
@media (max-width:1080px){.zac-body{grid-template-columns:164px minmax(0,1fr)} ... }
@media (max-width:720px){.zac-nav{...flex-wrap:nowrap;overflow-x:auto...} ... }
```
