# 19 — 审计历史持久化（P2 可选落盘 + 保留策略）

- 任务：`team task-50`（W27，P2 持久化）；实现代理：`w2-daemon`
- 约束：未操作设备、未刷机、未 commit；只改 `package/zte/zte-audit`、`02-daemon.md`、本报告
- 结论：**可选 JSONL 历史已落盘**；默认关闭（`persist=0`），开启后 1 Hz 批量追加到 `/etc/zte-audit/history/audit-YYYYMMDD.jsonl`（0600/目录 0700），按 `retain_days`（1–30，默认 3）和 `max_mb`（4–128，默认 16）每日轮转/清理；独立写线程不阻塞 poll，失败限流降级为纯内存；全部测试 PASS、编译 0/0。

---

## 0. 结论速览

| 项 | 值 |
| --- | --- |
| 新增配置 | `persist`（0/1，默认 **0**）、`retain_days`（1–30，默认 **3**）、`max_mb`（4–128，默认 **16**）：UCI/`config_get`/`config_set`/`uci commit` 全通；默认关，sanitize 越界钳制 |
| 落盘目录 | 默认 **`/etc/zte-audit/history`**（overlay/ubifs 持久区；目录 0700，文件 0600）；测试/现场可用环境变量 `ZTE_AUDIT_PERSIST_DIR` 重定向（不写 NAND） |
| 文件 | `audit-YYYYMMDD.jsonl`（**UTC+8 日**，产品时区固定，无 DST），每行一个 JSON 对象，字段与 `list`/CSV 同源（`seq/ts_ns/time/mac/ip/hostname/alias/proto/family/sport/dport/remote_ip/domain/engine/app_id/app_name/cat_id/group/action/flags/hw_offload/truncated/bytes/pkts`） |
| 写入 | 专用持久化线程，**1 次/秒**批量：从内存 ring 复制游标后的记录（≤256 条/批）→ 拼 JSONL → 单次 `write` + `fdatasync`；不占用 poll 线程/内核 ioctl 路径 |
| 轮转/清理 | 每 60 s + 启动 + 跨日时清理：删除日期早于 `today-(retain_days-1)` 的文件；目录总大小超 `max_mb` 时从最旧文件删；单日文件硬上限 `max_mb`（超限丢弃并计数，不越界） |
| 安全 | 目录 0700（已存在也 `chmod`）、文件 0600（`open`+`fchmod`）；无 shell；不含密钥 |
| 降级 | 目录不可写/磁盘满/IO 错误：限流 60 s 日志，记录继续走内存 ring；不崩溃、不阻塞轮询；`status.persist` 暴露 errors/dropped/last_error |
| 磨损 | 仅在**有记录**时 ≤1 次写入+fdatasync/秒（典型家庭流量 1–10 KB/s 文本，默认 16 MiB 上限 + 3 天保留）；掉电最多丢最后 ~1 s 历史；大量连接场景按批合并；NAND 写入量远低于 SQM/日志类服务 |
| 查询 | 本期只保证文件可读、可离线分析/导出（任务“可选 history 查询”未做，文件格式即 JSONL 可直接 `grep`/`jq`/导入 Excel） |
| 测试 | `--selftest` **546 断言 0 失败**（配置默认/范围/UCI、目录/文件权限、JSONL 逐行可解析、双日轮转、保留删除、容量删除、关闭 no-op、坏目录降级、ring 游标复制、status persist 块）；主机单测 **169/0**；`test-daemon.sh` **76 PASS**；ASan/UBSan/LSan 干净 |
| 编译 | `make clean + compile V=s`：exit 0、**0 error / 0 warning**；apk **90,910 B**；安装体 strip **225,840 B**；严格 `-Werror` 交叉链接 **226,048 B**；E:/WSL `MIRROR_IDENTICAL` |
| 资源 | host `--selftest` 峰值 **7,824 KB**（含持久化写 tmp）；daemon 新增常驻批缓冲 256×~256 B≈64 KB + 模块 <1 KB + 写线程栈按需（见 §0 末注） |

> daemon 新增常驻内存：批记录缓冲 `256 × sizeof(zam_rec)≈64 KB`（启动分配一次）+ `struct zam_persist`（<1 KB）+ 写线程栈（默认 8 MB 虚拟，RSS 按需）；JSON 行拼装缓冲按批动态分配，写后释放。

---

## 1. 配置

| 键 | 类型/范围 | 默认 | 说明 |
| --- | --- | --- | --- |
| `persist` | 0/1 | **0** | 开启 JSONL 历史落盘（实验；默认关避免无谓 NAND 写入） |
| `retain_days` | 1–30 | **3** | 保留今日 + 前 `retain_days-1` 天（UTC+8 日界） |
| `max_mb` | 4–128 | **16** | 历史目录容量上限；单日文件也不得超过该值 |

- UCI：`files/etc/config/zte-audit` 增加 `option persist '0'`、`option retain_days '3'`、`option max_mb '16'` + 注释。
- `config_get` 返回三键；`config_set` 接受任意子集（bool/范围校验，非法返回错误 JSON），成功后 `uci set/commit` 持久化；`cfg_gen` 递增并唤醒 poll/持久化线程，无需重启。
- `zam_cfg_sanitize()` 防御性 clamp（UCI 手改越界也不会超限）；`zam_cfg_engine_mask()` 不受影响。

## 2. 文件格式与目录

```
/etc/zte-audit/history/                 # 0700（不存在则 mkdir 0700；已存在 chmod 0700）
├── audit-20251210.jsonl                # 0600，按 UTC+8 日轮转
├── audit-20251211.jsonl
└── audit-20251212.jsonl
```

每行一个 JSON 对象（示例，字段与 `zte.audit list` 记录一致）：

```json
{"seq":123,"ts_ns":1765425600123456789,"mono_ns":9876543,"time":"2025-12-11 12:00:00","mac":"02:00:00:xx:xx:xx","ip":"198.51.100.10","hostname":"phone","alias":"手机","proto":"tcp","family":"ipv4","sport":51234,"dport":443,"remote_ip":"104.16.1.2","domain":"example.com","engine":"tls","app_id":1002,"app_name":"哔哩哔哩","cat_id":4,"cat_name":"影音流媒体","group_id":0,"group":"","action":"audit","flags":0,"hw_offload":false,"truncated":false,"bytes":1234,"pkts":5}
```

- 脱敏遵循当前 `mask_mac/mask_ip` 配置（落盘内容与 list/CSV 同一视图）。
- 富化信息（hostname/alias/app_name）在写入时解析；后续改名不会回写历史文件。
- 文件名日期为 **UTC+8**（与 rank/时间显示一致，避免设备 TZ 未初始化时漂移）；跨日自动切换到新文件。
- 为便于离线分析，文件不压缩（JSONL 文本；gzip 会增加 CPU/复杂度且 3 天 16 MiB 内收益有限）。

## 3. 写入/轮转/清理机制

### 3.1 异步批量写（1 Hz）

```
poll 线程:  kernel GET -> ring（不变）
持久化线程（独立）每秒:
  cfg_snapshot_gen()
  若 persist 关闭 -> 仅等待（零写入）
  ring_copy_since(cursor+1, batch[<=256])   # 读锁内拷贝，不阻塞 poll 的写锁
  按记录 wall_ns 分组（跨日切文件）
  audit-YYYYMMDD.jsonl: open(O_APPEND,0600)+fchmod+write+fdatasync+close
  cursor = last_seq
```

- 只写 ring 中**新增**记录（游标推进），重复写/丢写均避免；ring 被覆盖导致游标落后时按 `first_seq` 计 `dropped` 并继续。
- 用户 `clear` / 环 resize / 重新 enable 导致内核/用户态 seq 窗口重置时，检测 `cursor >= first_seq` 或 `cursor+1 < first_seq`，自动对齐到当前窗口，不重复、不卡死。
- 一个批次一次 `write` + 一次 `fdatasync`；无记录时不 fsync、不打开文件。
- 持久化线程异常（mkdir/open/write/fdatasync/容量满）→ `errors++`、`last_error` 记录 `errno`，daemon 60 s 限流 `ULOG_WARN`；内存 ring/其它接口不受影响。

### 3.2 轮转/保留/容量

- **轮转**：按记录 `wall_ns` 的 UTC+8 日期切换文件；跨日批次自动拆成两个文件。
- **保留**：每 60 s、启动后首写、以及跨日时扫描目录；`YYYYMMDD` 字典序即时间序，删除 `< today-(retain_days-1)` 的文件（默认保留今天+前两天）。
- **容量**：剩余文件总大小 > `max_mb` 时从最旧文件开始删除，直到 ≤ 上限（当前/今天文件最后才删；单文件写入前检查 `size+批次 > max_mb` → 丢弃本批并计数，绝不写爆）。
- 清理失败（unlink/opendir）只告警，不影响后续写；目录文件数上限 64（正常最多 30+1 个）。

### 3.3 安全/失败/磨损

- 目录 0700、文件 0600；`mkstemp` 风格的临时文件不使用（追加写，权限在 open 时指定并对已存在文件 fchmod）。
- 失败降级：内存模式继续（所有 ubus/UI 功能不受影响），日志限流 60 s；`status.persist.last_error` 可现场诊断。
- NAND 磨损：默认关闭；开启后写频率 ≤1 Hz 且仅在审计有新记录时；按行追加不重写文件；默认上限 16 MiB/保留 3 天，格式文本可读；fdatasync 保证断电仅丢最后约 1 s。建议仅在需要历史取证时临时开启，长期开启时把 `retain_days/max_mb` 设为实际需要的最小值。
- 掉电/强杀：最后 1 s 批次可能丢失；已 fsync 的批次完整（JSONL 行完整，最多最后一行因断电截断，解析时跳过残缺尾行即可）。

## 4. 可观测性

`zte.audit status` 新增：

```json
"persist":{"enabled":1,"retain_days":3,"max_mb":16,"records":12345,
           "files":3,"bytes":20480,"dropped":0,"errors":0,
           "last_write_ns":1765425600000000000,
           "dir":"/etc/zte-audit/history","last_error":""}
```

- `enabled` 反映**实际**写线程状态（目录创建失败会变 0，即使 UCI persist=1）；`records` 本次启动累计写入；`files/bytes` 为清理后目录统计；`dropped` 含容量/环覆盖/IO 丢弃；`errors` 失败尝试次数。

## 5. 测试

### 5.1 自动化（tmp 目录，不写 NAND）

`--selftest` 新增 `persistence: JSONL history + rotation/cleanup`：
1. 配置默认值（0/3/16）、UCI 解析（persist=1/retain=7/max=32）、sanitize clamp（99→30、1→4）。
2. tmp 目录 `0700`、文件 `0600` 权限断言。
3. 3 条记录跨两个 UTC+8 日写入 → 生成 `audit-20251210.jsonl`(1 行)/`audit-20251211.jsonl`(2 行)；逐行 `{...}` 且 `zam_rpc_validate_json()` 可解析；字段含 domain/engine/bytes。
4. 保留：创建 `audit-20251101.jsonl`，`retain_days=3` 清理后删除；容量：`retain_days=30/max_mb=4` 下创建 5 MiB 旧文件，清理后删除且目录 ≤4 MiB。
5. 关闭 `persist=0`：写入 no-op、不生成文件；坏目录 `/proc/...`：`configure` 失败返回 -1、`last_error` 非空（daemon 继续内存模式）。
6. ring 游标：3 条记录 `copy_since(0,max2)` → 2 条/last=2/first=1；`copy_since(last+1)` → 1 条。
7. `status` JSON 含 `persist` 块与 `retain_days`。

主机单测继续复用同一 selftest；`test-daemon.sh` 增加持久化静态检查（配置项/线程/env）。结果：`--selftest` **546/0**、单测 **169/0**、`test-daemon.sh` **76 PASS**、ASan/UBSan/LSan 干净。

### 5.2 设备复验清单（未执行，刷机后）

```sh
# 开启（默认关）
ubus call zte.audit config_set '{"persist":1,"retain_days":3,"max_mb":16}'
logread | grep "history persistence enabled"
ls -la /etc/zte-audit/history/            # 0700 目录/0600 文件，audit-YYYYMMDD.jsonl
head -1 /etc/zte-audit/history/audit-*.jsonl | jq .
ubus call zte.audit status | grep -A2 persist

# 造流量后看行数增长；关闭后不再增长
ubus call zte.audit config_set '{"persist":0}'
df -h /overlay; grep VmRSS /proc/$(pidof zte-auditd)/status
```

## 6. 限制/风险

| # | 项 | 说明 |
| --- | --- | --- |
| 1 | 无历史查询 API | 本期只落盘（任务允许“仅落盘供离线分析”）；`list` 不读历史文件；后续可用 `history=1` 扩展 |
| 2 | 重启重复 | 重启后 ring 从 1 开始，历史文件继续追加（seq 会重复，但 `ts_ns/time` 可区分）；不做跨重启去重/游标持久化 |
| 3 | 掉电 | 最多丢最后 ~1 s；最后一行可能残缺（JSONL 解析可跳过） |
| 4 | 容量满 | 丢弃新记录并计数（`dropped`），保留旧历史；可在 `status.persist` 观察 |
| 5 | 时钟 | 文件日界固定 UTC+8；系统时间被大幅回拨/前拨时文件日期随之变化（清理按当前时间） |
| 6 | NAND | 默认关闭；长期开启请最小化 retain/max；fdatasync 1 Hz 为设计上限 |
| 7 | 多进程 | 仅本 daemon 写该目录；手动放入的同名格式文件也会被清理逻辑管理 |
| 8 | 目录固定 | UCI 无目录键；`ZTE_AUDIT_PERSIST_DIR` 仅测试/调试用 |

## 7. 变更记录

| 时间 | 内容 |
| --- | --- |
| 06:0x | 新增配置三键（UCI/config_get/config_set/持久化/sanitize/JSON）；新增 `audit_persist.{c,h}`（JSONL 写、日轮转、保留/容量清理、0600/0700、fdatasync、错误计数） |
| 06:13 | daemon 独立持久化线程（1 Hz、ring 游标、gap/clear 对齐、失败限流降级）；`status.persist` 块；selftest 546/单测 169/test-daemon 76 PASS；编译 0 error/0 warning、apk 90,910 B、strip 225,840 B、严格 -Werror 链接 226,048 B；E:/WSL 一致 |

---

## 8. W29 修复：父目录不存在导致 `persist=1` 启用失败（2026-12-12 06:48）

实机复现：`persist=1` 后 `status.persist.enabled=false`、`errors=2`、不写文件；手工检查 `/etc/zte-audit` 不存在。

- **根因**：`ensure_dir()` 只做单层 `mkdir("/etc/zte-audit/history", 0700)`；父目录 `/etc/zte-audit` 未创建时返回 `ENOENT`（errno=2），`configure()` 失败并把 `enabled` 清零，随后每秒重试仍失败（错误计数增长），历史文件一个也不写。
- **修复**：新增 `mkdir_p(path, 0700)`，按 `/` 逐级创建所有缺失组件（`/etc/zte-audit` → `/etc/zte-audit/history`），每级：
  - `mkdir(0700)` 成功 → `chmod(0700)`；
  - `EEXIST` → `stat` 确认是目录（否则 `ENOTDIR`）→ `chmod(0700)` 校正；
  - 其它错误 → 返回 -1，`configure()` 记录 `last_error`、`enabled=0`，daemon 60 s 限流日志并保持纯内存模式（不崩溃、不阻塞 poll）。
- **状态**：目录创建成功后 `configure()` 清空 `last_error` 并保持 `enabled=1`；`status.persist` 立即为 `enabled:true`，随后正常写 `audit-YYYYMMDD.jsonl`；热开关/重试逻辑不变（每次 poll 循环按 `cfg_gen` 重新 configure）。
- **单测**：tmp 下 `no-such-parent/deeper/history`（两级父目录均不存在）→ `configure==0`、`enabled==1`、逐级目录存在且 **0700**、写入成功且文件 1 行；`status.persist.enabled==1/last_error==""`；坏目录（`/proc/...`）仍失败降级（`enabled==0` + 非空 `last_error`）。
- **⚠️ 后续发现**：初版 `mkdir_p()` 对**每个路径组件**都 `chmod(0700)`，包括 `/etc` → `/etc` 被改成 0700，ubusd（非特权用户 `ubus`）无法穿越 `/etc`，procd 卡在 “- ubus -”、无 init/网络（实机 boot 失败的真因，与内核 v4 无关）。lead 已修复为“只对本次创建的目录 + 目标目录 chmod，永不改 `/etc`”，并新增 preinit 修复脚本；详见 §11。
- **验证**：`--selftest` **575 断言 / 0 失败**；主机单测 **171 / 0**；`test-daemon.sh` **78 PASS / 0 FAIL / 0 SKIP**（新增递归 mkdir 静态检查）；ASan/UBSan/LSan 干净；`make clean/compile` 0 error/0 warning、apk **93,592 B**、strip **234,416 B**、严格 `-Werror` 链接 **226,344 B**；E:/WSL `MIRROR_IDENTICAL`。
- **设备复验**（未执行，刷机后）：`rm -rf /etc/zte-audit`（测试环境）→ `ubus call zte.audit config_set '{"persist":1}'` → `ls -ld /etc/zte-audit /etc/zte-audit/history` 应为 0700；`ubus call zte.audit status` 的 `persist.enabled=true/errors=0`；`head -1 /etc/zte-audit/history/audit-*.jsonl` 可读。

---

## 9. NAND 磨损取舍（默认关 / 1 Hz / 容量上限）

### 9.1 写入模型

- **默认 `persist=0`**：不创建目录、不打开文件、不 fsync，零写入（推荐默认）。
- 开启后：独立线程 **1 次/秒** 最多一批；仅在 ring 有**新记录**时才 `open(O_APPEND)`+`write`+**一次 `fdatasync`**；无记录不写、不 sync。
- 追加写不重写旧文件；跨日新建文件；清理只 `unlink` 旧文件（元数据量小）；单日文件硬上限 `max_mb`。
- 因此**物理写入量上限 ≈ max_mb/天 + 少量元数据**（容量检查在写前，超限丢弃并计 `dropped`，不会写爆），与流量无关。

### 9.2 估算

| 场景 | 记录率 | JSONL 量 | 建议配置 | 物理写入/天（上限） |
| --- | --- | --- | --- | --- |
| 家庭轻量（浏览/视频） | 0.03–0.2 条/s | ~1–10 MB/天? 实际行约 0.4–0.7 KB → 约 1–12 MB/天 | retain 1–3，max_mb 4–16 | 典型几 MB；最坏 max_mb |
| 重度（大量短连接/扫描） | 数十–数百条/s | 受 max_mb 硬限 | retain 1，max_mb 4 | ≤ 4 MB/天（超出丢弃） |
| 取证临时开启 | 任意 | 达上限即丢弃 | retain 1，max_mb 4–8，用完即关 | ≤ 4–8 MB/天 |

- **默认 3 天 / 16 MiB 上限**：最坏约 **16 MiB/天**（≈5.8 GiB/年）——对小型 SPI NAND 的 TBW 不可忽视；**不建议长期默认开启**。
- 低磨损建议 `retain_days=1, max_mb=4`：最坏 ≈4 MiB/天（≈1.5 GiB/年），仍建议只在需要历史时开启。
- `fdatasync` 每批一次：数据+必要元数据落盘；掉电最多丢最后 **~1 秒**（最后一行可能截断，JSONL 解析跳过残行即可）。
- 与 `retain_days` 配合：稳态区域约为 `retain_days × max_mb`（默认 48 MiB），ubifs/overlay 做磨损均衡；实际写入仍以新数据为主。

### 9.3 取舍建议

1. **默认关闭**，需要历史/取证时由用户手动 `config_set {"persist":1}`（UI 可加“临时开启 1 天”预设）。
2. 长期开启：`retain_days=1–3`、`max_mb=4–8`，并监控 `status.persist.bytes/dropped`；接近上限时清理旧文件/丢弃新记录。
3. 不落盘也能导出：`export` 写 `/tmp`（RAM）后拉取；需要跨重启历史才用持久化。
4. 更高需求（多天+大容量）应使用外部存储/远端 syslog（未实现），避免磨损板载 NAND。
5. 掉电/强杀风险接受：最多丢 1 s；历史文件按天可读，不要求事务性。

## 10. 持久化/保留策略验收清单

> 设备刷入后按序执行；`P=1` 表示已开启持久化。所有命令只读/配置，不刷机。

| # | 检查项 | 操作 | 预期 |
| --- | --- | --- | --- |
| 1 | 默认关闭 | `ubus call zte.audit status`（默认配置） | `persist.enabled=false`、`records=0`、无 `/etc/zte-audit/history`（除非此前创建） |
| 2 | 开启 | `ubus call zte.audit config_set '{"persist":1}'`；`logread | grep history` | 日志 “history persistence enabled”；`ls -ld /etc/zte-audit /etc/zte-audit/history` → **0700**；`status.persist.enabled=true` |
| 3 | **/etc 权限（boot 安全）** | `stat -c '%a' /etc`；`id ubus`；`ubus list` | `/etc` = **755**（绝不能 700）；ubus 用户存在；ubus/LuCI 正常 |
| 4 | 文件/权限 | 造流量后 `ls -la /etc/zte-audit/history`；`head -1 audit-*.jsonl` | 文件 `audit-YYYYMMDD.jsonl`、**0600**；每行 JSON 可解析、含 time/mac/ip/domain/engine/bytes 等 |
| 5 | 日轮转 | 跨 UTC+8 零点（或改系统时间/等次日） | 新建 `audit-<newday>.jsonl`；旧文件保留 |
| 6 | 保留（retain_days） | 放入伪造旧文件 `audit-<today-retain_days>.jsonl`；等 ≤60 s 或重启 | 旧文件被删除；`status.persist.files/bytes` 更新 |
| 7 | 容量（max_mb） | `config_set '{"max_mb":4}'` + 造大流量/伪造大文件 | 最旧文件被删；当前文件 ≤4 MiB；`dropped` 增长（不写爆） |
| 8 | 失败降级 | 将目录改为只读（`chmod 500`）后造流量，再恢复 | `status.persist.errors/last_error` 非空；audit/list 仍工作；恢复权限后自动继续写 |
| 9 | 关闭 | `config_set '{"persist":0}'` | 不再新增行；`enabled=false`；已有文件保留；重启不自动开启 |
| 10 | 重启保留 | reboot → `status`/文件 | 历史文件在 overlay 保留；新记录继续追加（seq 会从头，time 可区分）；无需手工修复 |
| 11 | 状态字段 | `status | jq .persist` | enabled/retain_days/max_mb/records/files/bytes/dropped/errors/last_write_ns/dir/last_error 合理 |
| 12 | 目录安全 | `ubus call zte.audit config_set '{"persist":1}'` 后检查 `/etc`、`/etc/zte-audit`、`history` | `/etc` 755；`/etc/zte-audit` 与 `history` 0700；`preinit` 脚本存在（见 §11） |
| 13 | 磁盘占用 | `du -sk /etc/zte-audit/history` 长时间运行 | ≤ 约 `retain_days × max_mb`（默认 ≤48 MiB）+ 少量元数据 |

## 11. Boot 安全：`/etc` 被 chmod 0700 的事故与修复（lead，2026-12-12）

### 11.1 根因

- W29 的 `mkdir_p()` 初版对路径**每个组件**执行 `chmod(0700)`，包括 `/etc`；`persist=1` 后 `/etc` 变成 `0700`。
- `ubusd` 以非特权用户 `ubus` 运行，**无法穿越 0700 的 `/etc`** → procd 卡在 `- ubus -`，所有 init 脚本/网络/LuCI 都不启动；表现像“内核 boot hang”，实际与内核 v4 无关。
- 该 bug 只在“持久化开启 + 重启”后显现；`--selftest` 在 tmp 目录运行无法暴露（tmp 父目录是测试进程自己的）。

### 11.2 修复（已由 lead 落地）

1. **`mkdir_p()` 只对本次新建的目录 + 目标目录 `chmod(mode)`**；`EEXIST` 的既有父目录**不再改权限**；显式跳过 `/etc`（防御性）。保留了目标历史目录 0700 的意图。
2. **preinit 修复脚本** `files/lib/preinit/99_zte_audit_repair_etc`（安装到 `/lib/preinit/`，mount_root 之后、procd 之前运行）：
   - 若 `/etc` 是 `700/0700` → `chmod 0755`；
   - 若 overlay `/etc/passwd` 缺少 `ubus` 用户（调试时被改）→ 从 `/rom/etc/passwd` 恢复并 0644；
   - 只用 shell/`stat`/`chmod`/`cp`，不依赖 ubus/log，失败安全返回。
3. 已损坏设备：preinit 启动前修复 → 可正常启动；之后 `persist` 仍可安全开启（父目录不改权限）。

### 11.3 验收/回归

- `stat -c '%a' /etc` 必须 755；`/etc/zte-audit`、`/etc/zte-audit/history` 0700；文件 0600。
- `test-daemon.sh` 增加静态检查：preinit 脚本存在、`sh -n` 通过、`mkdir_p` 含 `/etc` 保护。
- 设备验证：开启 persist → reboot 两次 → ubus/LuCI/网络正常；`logread` 无 preinit 报错。

---

## 12. W33：ABI v4 恢复后的持久化行为（2026-12-12 12:44）

- W32 内核 v4 teardown 加固完成后，daemon 重新启用 ABI v4；持久化 JSONL 的行格式/保留策略**不变**，但 `bytes/pkts` 会在流结束时由 UPDATE 得到精确值：
  - 尚未落盘的新记录：持久化线程直接写入合并后的 `bytes/pkts`；
  - 已落盘的记录随后收到 UPDATE：daemon 追加更正行 `{"seq":N,"bytes":X,"pkts":Y,"action":"update","time":"..."}`；离线分析按 `seq` 取最后一行合并（JSONL 兼容旧解析器：未知 `action` 字段可忽略）。
- 验证/构建（W33）：selftest **575/0**、单测 **171/0**、`test-daemon.sh` **79 PASS**、ASan 干净；apk **94,234 B**、strip **234,416 B**、严格 `-Werror` 链接 **226,344 B**；E:/WSL 一致。
- Boot 安全修复（§11）在 v4 恢复后**保持不变**：`mkdir_p` 只 chmod 新建目录+目标、跳过 `/etc`；preinit 修复脚本仍在包内。

## 13. 最终实机验证与修复记录（SG350H，2026-12-12）

最终固件：`zwrt-audit-sg350h-final.bin`（sha256 `7e42e6e342ca5b4131eda1abc4dde3489a795d66dfcf3a19d4f5a55bb2eb418d`）。

### 13.1 本轮修复的持久化缺陷

1. **空闲重放**：`persist_thread()` 在 `n==0`（已追平 ring head）时误把 `cursor >= first` 当作 ring 重建，导致每轮把整个窗口重写一次；文件 30–40 分钟写满 16 MiB。修复：用 `zam_ring_seq_bounds()` 同时取 oldest/head，只有 `cursor > head`（ring 换代）才重置；仅 `cursor+1 < first` 才计 gap 丢记录。
2. **状态字节/文件数不更新**：`status.persist.bytes/files` 只在 cleanup 时重算。修复：`flush_group()` 成功后累加实际写入字节、首次创建文件时增加 files；configure/启动时扫描目录并重算，重启后立即准确。
3. **重启后记录数归零**：`status.persist.records` 只是本次运行计数。修复：启动时统计历史文件行数，status 显示已有历史总行数。
4. **重启后 seq 代冲突**：daemon/ring 重启后 seq 从 1 重新开始，历史中会再次出现相同 seq。修复：每条历史行和 UPDATE 更正行增加 `"run":<单调启动 ns>`，消费者按 `seq + run` 合并，`seq` 仍保持 ring 内简单语义。

### 13.2 最终验收数据

- 持久化开启后：`/etc` 0755；`/etc/zte-audit`、`history` 0700；`audit-YYYYMMDD.jsonl` 0600 root。
- `status.persist`：`files=1`、`records=176`、`bytes=63625`（与文件实际 `stat` 大小 63625 一致），`dropped=0`、`errors=0`。
- 空闲 30 秒不再重放；流量后新增记录按时间/seq 追加，UPDATE 更正行独立追加。
- 启动时 retention 清理可删除超期文件（`audit-20260101.jsonl` 在 daemon 启动后移除）。
- UI「设置 → 历史持久化」中文显示，开关/保留天数/单日容量可编辑并保存（UCI 变化经 `ubus config_set` 生效），状态字段实时显示。

### 13.3 已知/可接受行为

- 历史文件按 UTC+8 日期分文件；`seq` 每个 ring 代从 1 开始，必须配合 `run` 字段或 `time` 字段区分代。
- UPDATE 更正行会让“行数”大于唯一 `seq` 数（每条 UPDATE 是一行独立更正），这是设计行为。
- retention 清理最多延迟一个 `PERSIST_CLEANUP_NS`（60 s），启动/配置时立即执行一次。
