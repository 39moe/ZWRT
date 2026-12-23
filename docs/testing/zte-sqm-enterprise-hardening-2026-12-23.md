# zte-sqm 企业级 QoS / 流控控制台增强说明（2026-12-23）

- 真机：STAR SG350H / ZX279133，固件 `r39014-e715f825e0`（含 PR #446、#487 与本次增强）
- 页面路径：`/cgi-bin/luci/admin/network/zte-sqm`
- 变更范围：**仅前端展示层与输入校验**，未改动任何后端 RPC 语义、统计口径或守护进程行为
- 基线：`upstream/next` `99ebd60b14`

## 1. 评估结论

以企业网络运维用户与 UI 设计师双视角审查，结论为：**功能纵深已达企业级水准，可运维性（输入可控性）与呈现一致性未达企业级**。

| 维度 | 评估前 | 评估后 |
| --- | --- | --- |
| 策略配置 | 38 项配置，逐项有 range 校验，但**跨字段组合无约束** | 补齐 3 组跨字段一致性校验 + 2 项格式校验 |
| 带宽保障与限制 | 上/下行总量、per-client CIR/PIR、per-queue caps、硬件令牌桶四级齐全 | 保持不变 |
| 优先级 / 队列 | Q0–Q7 DWRR、strict_mask 严格优先、PON SECSCH SP+WRR | 保持不变 |
| 规则管理 | OAF 库上传/校验/热加载 + 自定义 cfg + 时段策略 + 应用限速 | 保持不变 |
| 状态统计 | 队列热谱、命中排行、24h 时段、实时流表 | 实时流表**增列排序 + 表头吸顶** |
| 异常反馈 | 命令成功即提示成功 | **增生效回读校验**，未真正下发时明确告警 |
| 操作效率 | 监控与配置同页，配置被埋在页面底部 | **配置独立成第 6 页签** |
| 信息层级 | 5 页签混合监控与配置 | 6 页签职责单一 |
| 视觉一致性 | 视觉语言统一 | 保持统一，并消除排序表头的 `null` 文本节点 |

## 2. 关键差距与优化项

### P0-1 跨字段一致性校验（已实施）

各数值项单独合法，但组合矛盾时守护进程会**静默改写**，运维无从知晓自己的配置没生效：

| 组合 | 后端行为 | 现在的表现 |
| --- | --- | --- |
| `autorate_min_pct` > `autorate_max_pct` | 静默把 min 改成 max | 阻断保存并提示 |
| `autorate_inc_ms` <= `autorate_dec_ms` | 两个阈值合并，调节带消失 | 阻断保存并提示 |
| `ds_bt_percent` >= `ds_bulk_percent` | BT 桶挤占 Bulk 桶 | 阻断保存并提示 |

守护进程侧的实际改写逻辑见 `package/zte/sqm-npu-policy/src/sqm_ctl_policy.c`：
`autorate_min_pct`/`max_pct` 在 10–100 / 10–120 区间被 clamp，且 `if (min_pct > max_pct) min_pct = max_pct;`。

实现方式：新增 `makePairValidator()`，在 `o.validate` 中成对校验，并通过 `option.triggerValidation()` 让**两侧同时**报错。

门控：校验仅在对应特性启用时生效（Autorate 检查 `autorate=1`；下行共享上限检查 `ds_bt_mode ∈ {auto, police}`），避免特性关闭时对存量旧值误报。

### P0-2 缺失的格式校验（已实施）

| 配置项 | 原状态 | 现在 |
| --- | --- | --- |
| `pon_sp_qmask` | 无校验，非法值被 `strtoul()` 静默解析为 0，光口二级调度退化为普通 WRR | 校验十六进制格式与 0x00–0xFF 范围 |
| `autorate_reflectors` | 无校验，非法探测节点被丢弃后回退到内置默认值 | 校验每个条目为合法 IPv4 |

### P0-3 存量配置与 UI 约束不一致（已实施）

设备实测 `sqm-npu.wan.q0_cap_percent=100`，而 UI 的 `datatype` 上限是 80，导致**用户一进页面就看到该字段被标红**（后端实际接受 0–100，`> 100U` 才 clamp）。UI 范围已放宽到 `range(0,100)`，与守护进程一致。

系统排查结果：其余 15 个带 `range()` 的配置项与守护进程 clamp **全部一致**（UI 更严格者属合理安全网）。

### P1-4 实时流表排序（已实施）

实时流表常有 80 行，查找最忙流只能靠肉眼。已增列排序：

- 可排序列：协议、队列、实时速率、累计流量
- 点击表头切换升/降序，当前排序列高亮并显示 `▲`/`▼`
- 排序状态在轮询刷新中保持
- 表头吸顶（`position: sticky`），560px 容器内滚动 3617px 高度时表头固定

顺带把「速率」与「累计流量」拆成两列，使排序目标与显示列一致。

### P1-5 配置区独立成页签（已实施）

原布局把配置表单放在「流控总览」页面底部，需要长距离滚动才能找到。现在配置独立为第 6 个页签「参数配置」，且页面顶部的「保存 / 保存并应用」按钮**仅在配置页签可见**——按钮出现在不相关的地方本身就是信息层级问题。

### P1-6 限速操作生效回读（已实施）

守护进程对限速命令返回 0 只代表「请求被接受」，不代表规则真正写入了硬件（例如 MAC 解析失败、令牌桶池已满、队列不存在）。现在限速操作后回读 `status` 快照做校验：

| 类型 | 校验依据 |
| --- | --- |
| 整机 MAC 限速 | `host_limits[]` 中按 `ip` 匹配，且 `programmed === true` |
| 单流 / 端口组限速 | `flow_caps[]` 中存在对应条目 |
| 应用 / 分类限速 | `app_limits[]` 中存在对应条目 |

校验不通过时以 warning 明确提示「命令返回成功，但规则未真正生效」，而不是谎报成功。

## 3. 实现要点与踩坑

### 3.1 LuCI 的 `dom.append()` 会把 null 子元素变成文本 "null"

`feeds/luci/modules/luci-base/htdocs/luci-static/resources/luci.js` 的 `append()`：

```js
if (this.elem(children[i]))
    node.appendChild(children[i]);
else if (children !== null && children !== undefined)      // 检查的是数组，不是元素
    node.appendChild(document.createTextNode(`${children[i]}`));
```

第二个条件判断的是**数组本身**（恒为真），因此数组里的 `null` 元素会被渲染成字面量 `null`。本文件既有代码用 `.filter(function(x) { return x != null; })` 规避，本次新增的排序表头沿用同一模式。

### 3.2 LuCI 的选项校验只在特定时机触发

- 单项 `datatype` 范围校验：读取/提交时生效，输入过程中不实时标红
- `o.validate` 自定义校验：同样在提交时生效
- 跨字段校验：通过 `option.triggerValidation()` 主动触发，因此改动一个字段会连带校验兄弟字段，**两侧同时标红**

### 3.3 `depends` 与懒渲染

配置表单是 tabbed section，未激活的 tab 控件不会渲染；且字段受 `depends` 约束时只有条件满足才可见。真机验证需先勾选「启用 SQM」，再进入对应 tab 勾选特性开关，否则字段不可见。

### 3.4 翻译加载时机

LuCI 通过 `/cgi-bin/luci/admin/translations/<lang>` 注入 `window.TR`（key 为 msgid 的哈希）。新增 msgid 必须：

1. 用 `_('...')` 包裹（英文原文作为 msgid）
2. 在 `po/zh_Hans/zte-sqm.po` 中补 `msgstr`
3. 用 `staging_dir/hostpkg/bin/po2lmo` 编译为 `.lmo` 并安装到 `/usr/lib/lua/luci/i18n/`

## 4. 真机验证

### 4.1 单元测试

`tmp/test_validators.js` 在 Node 中抽取并直接执行 `makePairValidator()`，覆盖 lt/gt 双向、门控、兄弟字段联动触发、非法输入不抛异常：

```
PASS: 21  FAIL: 0
```

### 4.2 页面回归（Playwright，Chromium headless，1600×1100，zh-CN）

```
6 个页签全部就位：
  1 · 流控总览      2 · 终端行为画像   3 · 时段管控策略
  4 · 应用规则中心  5 · 实时硬件流表   6 · 参数配置

参数配置   mapVisible=true   actionsVisible=true    （表单与保存按钮正确显示）
其余页签   mapVisible=false  actionsVisible=false   （表单与按钮正确隐藏）
实时流表   sortTh=4                               （4 个可排列表头）
裸英文文本节点 0
控制台错误 0
```

### 4.3 排序

```
初始       sorted col = 累计流量 / 每秒报文数 ▼   top3 = 42.1 MB / 34.2 MB / 33.3 MB
点击切换   sorted col = 累计流量 / 每秒报文数 ▲   top3 = 52 B / 52 B / 52 B     CHANGED = True
点击协议列 sorted col = 协议 ▲                  top3 = TCP / TCP / TCP
表头吸顶   position = sticky，scrollTop 300 前后表头 top 均为 341（容器 560px / 内容 3617px）
```

### 4.4 跨字段校验（真机保存链路）

非法组合在**保存时**被守护进程与 LuCI 共同拦截，配置未写入 UCI：

```
填入 autorate_min_pct=90 / autorate_max_pct=85 → 点击「保存」
  → 两个字段同时标记 cbi-input-invalid
  → 页面报错：
     选项"动态调速最低保底（基准带宽 %）"包含无效的输入值。
     「动态调速最低保底（基准带宽 %）」必须小于「动态调速最高上限（基准带宽 %）」；该组合会被守护进程静默改写。

填入 autorate_inc_ms=10 / autorate_dec_ms=4  → inc 与 dec 同时标记 invalid
填入 ds_bt_percent=90 / ds_bulk_percent=85     → 两个字段同时标记 invalid
恢复合法值                                    → invalid 标记立即解除

设备侧确认（保存被拒后）：
  uci show sqm-npu.wan | grep autorate  →  空（未写入任何 autorate 配置）
```

### 4.5 存量配置兼容

```
q0_cap_percent 范围放宽前后对比：
  修正前  页面加载即有 1 个 cbi-input-invalid（q0_cap_percent=100 越界）
  修正后  基线 invalids = []（与守护进程 0–100 接受范围一致）
```

## 5. 优化范围与涉及模块

| 文件 | 变更 | 性质 |
| --- | --- | --- |
| `package/zte/luci-app-zte-sqm/htdocs/luci-static/resources/view/network/zte-sqm.js` | +360 / −23 | 前端展示层 + 输入校验 |
| `package/zte/luci-app-zte-sqm/po/zh_Hans/zte-sqm.po` | +39 | 翻译条目 |

**未触及**：`package/zte/sqm-npu-policy/`（守护进程与 CLI 一行未改）、任何 RPC 方法签名、任何统计口径、任何硬件下发逻辑。

**明确不引入**：新功能模块、新 RPC、新配置项、新统计维度。本次只做既有功能的可运维性与呈现一致性增强。

## 6. 可验证的验收标准

| # | 验收项 | 判据 | 验证方式 |
| --- | --- | --- | --- |
| A1 | 六个页签齐备 | 导航出现「6 · 参数配置」 | Playwright 遍历 |
| A2 | 配置与监控分离 | 参数配置页表单可见、保存按钮可见；其余页签二者均隐藏 | Playwright 断言 `mapVisible` / `actionsVisible` |
| A3 | 流表可排序 | 点击 4 个表头均产生升/降序切换，顺序正确 | Playwright 读取前 3 行比对 |
| A4 | 表头吸顶 | 滚动 300px 后表头位置不变 | 读取 `getBoundingClientRect().top` |
| A5 | 跨字段校验阻断保存 | 3 组矛盾组合在保存时被拒，两个字段均标 invalid | Playwright 点「保存」+ 设备侧 `uci show` 复核 |
| A6 | 非法格式被拒 | `pon_sp_qmask=zzz`、`autorate_reflectors=not-an-ip` 保存被拒 | 同上 |
| A7 | 合法值不误报 | 基线 `cbi-input-invalid` 数量为 0 | Playwright 断言 |
| A8 | 存量配置不误标红 | `q0_cap_percent=100` 不再标红 | Playwright 基线断言 |
| A9 | 校验器逻辑正确 | 21 项单元测试全通过 | `node tmp/test_validators.js` |
| A10 | 无视觉污染 | 页面无裸英文、无 `null` 文本节点 | Playwright 文本扫描 + 截图复核 |
| A11 | 无运行时错误 | 控制台 0 条真实错误 | Playwright console/pageerror 采集 |
| A12 | 守护进程未受影响 | `sqm-npu-policy/` 零改动；既有 22 个 CLI 子命令行为不变 | `git diff --stat` |
