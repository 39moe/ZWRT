# 18 — W26：flow teardown 回填真·每流 bytes/pkts（uapi ABI v4）

- 执行代理：`w1-kernel-audit`（团队任务 `task-49`）
- 问题：P2-2 的每流 bytes/pkts 由 daemon 每 5 s 只读 `sqm-npu-ctl connections` 快照并按 5 元组 join；**短流/已 offload 的流在快照中已消失，bytes/pkts 恒为 0**，画像精度不足。
- 方案：内核在 **flow 生命周期结束时**（`flow_offload_free()`）为该流 push 一条 `action=UPDATE` 审计记录，携带该流真实总 bytes/pkts 并 `ref_seq` 指回原始审计记录；daemon 按 `ref_seq` 合并即可（W2 适配）。uapi 升 **ABI v4**，仅 rec 尾部 +8B（`ref_seq`/`pkts`），槽 176 B 不变。
- 回归：`prepare` 0 offset/0 fuzz、`compile -j12` exit 0。未改 daemon/LuCI，未刷机/commit。

---

## 0. 结论速览

| 项 | 值 |
|---|---|
| `sizeof(struct zte_sqm_audit_rec)` | **175 B**（167→+`__u32 ref_seq` @167、+`__u32 pkts` @171；packed） |
| 环槽 `ZTE_SQM_AUDIT_REC_SIZE` | **176 B 不变**（175 ≤ 176，pad 1） |
| `sizeof(struct zte_sqm_audit_get)` | **11 212 B**（12 + 64×175；旧 10 700） |
| INFO | 28 B 不变；`abi_version = 4` |
| 新 action | `ZTE_SQM_AUDIT_ACT_UPDATE = 3` |
| UPDATE 记录语义 | `ref_seq`=原记录 seq；**`ts_ns` 字段复用为流总 bytes（u64）**；`pkts`=流总包数；`domain_len=0`/`domain` 全 0；5 元组/mac/engine 与原记录一致 |
| 触发点 | `flow_offload_free()`（正常超时、offload 删除、teardown 后的释放）新增 `nf_flow_sqm_flow_destroy(flow)` |
| 每流条数 | **最多 1 条**（每连接 mark 表 take-and-clear，消费后不可再取） |
| 计数来源 | `flow->sqm_bytes/pkts[2]`（含软件 + 硬件 final stats）；为 0 时回退 conntrack acct 扩展 |
| 开销 | 审计关：每次 flow 释放 1 次 mask 读取即返回；审计开：mark 表查找（ct_tags_lock）+ 1 条环记录；不改变转发/offload |
| 其它 | 无审计记录的流不产生 UPDATE；记录环满时与普通记录一样被覆盖/计入 dropped |

---

## 1. uapi ABI v4（`include/uapi/linux/zte_npu_ctl.h`）

### 1.1 版本与 action

```c
#define ZTE_SQM_AUDIT_ABI_VERSION       4U
#define ZTE_SQM_AUDIT_REC_SIZE          176U   /* 槽 stride，不变 */

enum zte_sqm_audit_action {
	ZTE_SQM_AUDIT_ACT_FORWARD = 0,
	ZTE_SQM_AUDIT_ACT_AUDIT = 1,
	ZTE_SQM_AUDIT_ACT_DROP = 2,
	ZTE_SQM_AUDIT_ACT_UPDATE = 3,	/* flow-end 汇总记录（ABI v4） */
};
```

### 1.2 rec 尾部（唯一的结构变化，现有字段偏移全部不变）

```c
struct zte_sqm_audit_rec {
	/* ... 167 B 与 ABI v3 完全一致 ... */
	/*
	 * ABI v4 flow-end UPDATE 记录（action == ZTE_SQM_AUDIT_ACT_UPDATE）：
	 *  - ref_seq : 该流原始审计记录的 seq
	 *  - ts_ns   : 复用为流总 bytes（u64）
	 *  - pkts    : 流总包数
	 *  - domain_len == 0 / domain 全 0；5 元组、mac、engine 与原记录一致
	 * 普通记录这两个字段为 0。
	 */
	__u32 ref_seq;          /* 0 for regular records */
	__u32 pkts;             /* 0 for regular records */
} __attribute__((packed));
```

偏移表（host gcc 实测）：`ref_seq=167`、`pkts=171`、`domain=71`、`domain_len=63`，总长 175。`_IOC_SIZE`：INFO 28（不变）、**GET 11 212**、SET 16（不变）、GET_SAMPLE 11 720（不变）。

> 注意：`ts_ns` 对 `action=UPDATE` 不是时间戳而是 bytes；daemon 必须先判 `action` 再解释。

### 1.3 ABI 兼容

v3 用户态在 v4 内核上：`GET` 的 `_IOC_SIZE` 10 700 ≠ 11 212 → `-ENOTTY`；`INFO`/`SET`/`GET_SAMPLE` 尺寸未变但仍以 `INFO.abi_version==4` 为准。**daemon（W2）需同步 uapi 头并处理 UPDATE 合并**。

---

## 2. 内核实现（740）

### 2.1 记录 seq 的保存：每连接 mark 表（懒分配）

```c
struct nf_sqm_audit_mark {
	unsigned long		ct_key;		/* nf_conn 指针 */
	u64			seq;		/* 原始审计记录 seq */
	u16			tuple_hash;
	u8			engine;		/* 原记录 engine */
	bool			used;
};
```

- 表 `sqm->audit_marks`（256 项 × 32 B = 8 KiB）**与审计环一起懒分配**（`set_cfg` 首次 enable 时 `kvmalloc`，关闭/释放时 `kvfree`）——避免把 `struct nf_sqm_net` 撑过 500 KB 的编译期断言（曾触发 `static_assert(sizeof(nf_sqm_net) <= 500000)`）。
- `nf_sqm_audit_push_flow()` 在记录入环拿到 `seq` 后，把 `(ct, tuple_hash, seq, engine)` 写入该表（仅审计开启且 `ct != NULL` 时；DNS hook 无 ct，不写）。
- 4 路线性探测 + `ct_tag_rr` 轮转替换，复用 `ct_tags_lock`。

### 2.2 teardown 触发点

`nf_flow_table_core.c` 的 `flow_offload_free()`（所有 flow 销毁路径的必经点：GC 超时、offload 删除、teardown 后释放）：

```c
void flow_offload_free(struct flow_offload *flow)
{
	nf_flow_clients_deactivate(flow);
	nf_flow_sqm_flow_deactivate(flow);
	/* ABI v4: final HW stats already accounted; emit the UPDATE record */
	nf_flow_sqm_flow_destroy(flow);
	switch (flow->type) { ... }
	call_rcu(&flow->rcu_head, flow_offload_free_rcu);
}
```

为什么不在 `nf_flow_sqm_flow_deactivate()`（teardown 时也会调用）发：`flow_offload_work_del()` 会先收集 HW final stats 并 `flow_offload_stats_account()`（→ `nf_flow_sqm_account(..., hw=true)`）再进入 `flow_offload_free()`，只有在这里才能拿到**完整**的流总量；teardown 阶段的 deactivate 只做 SQM 队列/探测收尾，不产生 UPDATE。

### 2.3 `nf_flow_sqm_flow_destroy()`

```c
void nf_flow_sqm_flow_destroy(struct flow_offload *flow)
{
	if (!flow || !flow->ct) return;
	sqm = rcu_dereference_raw(nf_ct_net(flow->ct)->ft.sqm);
	mask = READ_ONCE(sqm->audit_enable_mask);
	if (!(mask & ZTE_SQM_AUDIT_EN)) return;          /* 零开销路径 */
	if (!nf_sqm_audit_mark_take(sqm, flow->ct, &seq, &engine))
		return;                               /* 该流无审计记录 */
	nf_sqm_audit_flow_totals(flow, &bytes, &pkts);
	orig_is_wan = nf_sqm_tuple_egress_is_wan(...);
	nf_sqm_extract_endpoints_ct(flow->ct, orig_is_wan, &family,
				    &lan_ip, &lan_port, &peer_ip, &peer_port, &l4proto);
	mac_slot = READ_ONCE(flow->sqm_mac_slot);   /* 同原记录 */
	nf_sqm_audit_push_flow(sqm, NULL, family, l4proto, &lan_ip, lan_port,
			       &peer_ip, peer_port, mac, has_mac, mac_slot,
			       engine, ZTE_SQM_AUDIT_ACT_UPDATE, 0, NULL, 0,
			       0, (u32)seq, (u32)pkts, bytes, NULL);
}
```

- `nf_sqm_audit_mark_take()` **取出并清零**，保证每连接最多 1 条 UPDATE；同时避免 daemon 重复合并。
- `nf_sqm_audit_flow_totals()`：
  ```c
  bytes = atomic64_read(&flow->sqm_bytes[ORIG]) + atomic64_read(&flow->sqm_bytes[REPLY]);
  pkts  = atomic64_read(&flow->sqm_pkts[ORIG])  + atomic64_read(&flow->sqm_pkts[REPLY]);
  if (!bytes && !pkts)   /* 未走 SQM 记账的流：回退 conntrack acct */
      bytes/pkts = sum(acct->counter[dir].bytes/packets);
  ```
- `nf_sqm_audit_push_flow()` 对 UPDATE 记录：跳过 engine-bit 门禁与 UDP/443 去重、不写 mark 表、不触发 QUIC 采样；`rec.ts_ns=bytes`、`rec.ref_seq=seq`、`rec.pkts=pkts`、`action=UPDATE`、domain 空。
- 无审计记录/审计关闭的 flow 只多 1 次 mask 读取，不分配、不加锁。

---

## 3. daemon（W2）适配说明

1. 同步 v4 uapi 头；先 `INFO` 校验 `abi_version == 4`。
2. 收到 `action == ZTE_SQM_AUDIT_ACT_UPDATE` 的记录：**不当作新事件展示**，按 `ref_seq` 找到环内原始记录并回填 `bytes = rec.ts_ns`、`pkts = rec.pkts`；之后 `ref_seq` 失效（只此一条）。
3. 原 record 可能已被环覆盖（长流）：此时可丢弃 UPDATE 或只更新统计，不影响其它记录。
4. GET 缓冲 11 212 B（`sizeof(struct zte_sqm_audit_get)`），记录 stride 175。
5. UPDATE 的 `domain_len=0`、`ts_ns` 非时间戳；`engine` 与原记录相同，可用于统计。

---

## 4. 验证

### 4.1 host uapi v4 布局（gcc `-std=gnu11 -Wall -Wextra`）

```
rec=175 get=11212 info=28 cfg=16 sample=1462 sample_get=11720
rec offsets: ref_seq=167 pkts=171 domain=71 domain_len=63
_IOC_SIZE INFO=28 GET=11212 SET=16 GET_SAMPLE=11720
OK
```

### 4.2 补丁应用（0 offset / 0 fuzz）

```bash
cd ~/next && make target/linux/prepare QUILT= V=s 2>&1 | tee /tmp/v4-prepare.log
# PREPARE_EXIT=0；92 补丁全部 plaintext 应用
# offset|fuzz|FAILED|reversed 计数 = 0
# 应用后 5 个文件（uapi/header/sqm.c/core.c/offload.c）与编辑参考逐字节一致
# 740/741 反向 dry-run OK；对 newbase 干净副本 git apply --check 均 OK
```

### 4.3 编译

```bash
cd ~/next && make target/linux/compile V=s -j12 2>&1 | tee /tmp/v4-kernel-build.log
# EXIT=0；error=0；undefined=0；内核源码 warning=0
# 3 条 WARNING 为既有 OpenWrt package feeds 依赖告警；
# 另 2 条 "modules.order modification time in the future / Clock skew" 为 WSL
# 文件系统时钟伪影（非代码告警，重跑即消失）
# time: target/linux/compile#3592.15#308.84#347.18  (user#sys#real，墙钟≈347s)
```

| 产物 | 大小 | 相对 W25（17 号报告） |
|---|---|---|
| `nf_flow_table.ko` | 1 503 392 B（`.text 143 787`） | +9 608 B / `.text` +1 104 B |
| `nf_flow_table_sqm.o` | 652 376 B（`.text 87 855`） | +10 312 B / `.text` +1 168 B |
| `fnoffload.ko` | 647 472 B | **不变**（741 的 offload.c 代码未变） |
| `vmlinux` | 96 625 000 B | 不变 |

新增/变化符号（`nm -S`）：`nf_flow_sqm_flow_destroy` **672 B**（新导出、flow 释放钩子）、`nf_flow_sqm_audit_set_cfg` 576→**668 B**（mark 表懒分配/释放）、`nf_sqm_audit_push_flow.isra.0` 1 008→**1 432 B**（写 mark + UPDATE 分支）；`nf_sqm_audit_flow_totals` 被内联进 destroy。

### 4.4 补丁/同步

| 文件 | 大小 | md5 |
|---|---|---|
| `740-…sqm-audit-ring.patch` | 61 134 B（30 hunk，含 core.c） | `579e7992bbc025c40b87f0be857b4dfc` |
| `741-…ctl-sqm-audit-ioctl.patch` | 11 023 B（2 hunk） | `dbfd09a9a6b789d632284977dd4d70a6` |

WSL `~/next/target/linux/zte/patches-7.3/` 与 `/path/to/next\target\linux\zte\patches-7.3\` md5 一致；E: 仓库 HEAD `18d516656e`，740/741 为工作区未提交修改（待 lead 统一提交）。

---

## 5. 限制 / 风险

| # | 项 | 说明 |
|---|---|---|
| 1 | **UPDATE 依赖审计记录** | 只有产生过审计记录的流才有 UPDATE（`rec_seq` 关联）；未被任何引擎采样到的流仍无 bytes/pkts（daemon 可继续用 connections 快照兜底） |
| 2 | **HW final stats 时序** | 已确认 `flow_offload_work_del()` 在 `flow_offload_free()` 之前 `flow_offload_stats_account()`；但 offload 驱动对“删除时仍能上报 final stats”的保证需实机验证（`ZTE_NPU_FLOW...` 统计通道）；异常路径下 totals 可能偏小，回退 ct acct 仅在 totals 全 0 时生效 |
| 3 | **记录环覆盖** | UPDATE 也是普通环记录，4096 条环在高速短流场景可能被覆盖；daemon 可按 1 s 轮询降低丢失 |
| 4 | **pkts 为 u32** | UPDATE 记录 `pkts` 字段 32 位；超 42.9 亿包的长流会回绕（实际几乎不可能，且 bytes 为 u64） |
| 5 | **ABI v4 破坏性** | v3 daemon 的 GET 尺寸不符 → `-ENOTTY`；daemon 必须与内核同步升级 |
| 6 | **ts_ns 复用** | 仅 `action=UPDATE` 时 `ts_ns` 代表 bytes；daemon 先判 action，避免时间轴错乱 |
| 7 | 未做真机验证 | 本轮仅 WSL 编译 + host 布局校验；需刷机后确认 UPDATE 记录出现、bytes/pkts 与 `sqm-npu-ctl connections` 口径一致 |

---

## 6. 复现

```bash
cd ~/next && git log --oneline -1        # 6fa8fa7756
make target/linux/prepare QUILT= V=s 2>&1 | tee /tmp/v4-prepare.log
grep -ciE "offset|fuzz|FAILED" /tmp/v4-prepare.log    # -> 0
make target/linux/compile V=s -j12 2>&1 | tee /tmp/v4-kernel-build.log
# 期望 EXIT=0 / 0 error
gcc -std=gnu11 -Wall -Wextra -I<uapi目录> t.c -o t && ./t
# 期望 rec=175 / get=11212 / abi=4 / ref_seq=167 / pkts=171
```

相关：[15-quic-sampler.md](15-quic-sampler.md)（QUIC 采样）、[17-quic-meta-push.md](17-quic-meta-push.md)（QUIC_META pre-push）、[12-flow-bytes.md](12-flow-bytes.md)（P2-2 daemon connections join，本任务替代其数据源）。

---

## 7. W2 daemon 适配（task-51，2026-12-12 06:34）

W1 的 ABI v4 已落地，daemon 侧完成适配并消费 UPDATE 记录：

1. **uapi v4 同步**：`src/zte_audit_uapi.h` rec **175 B**（`ref_seq@167`、`pkts@171`）、槽 176（不变）、`GET=11212 B`、`INFO abi_version=4`、`ACT_UPDATE=3`；`_Static_assert` 覆盖 sizeof/offset/`_IOC_SIZE`。daemon 启动 INFO 校验 `abi_version==4`（`zam_audit_abi_compatible()`）；旧 v3 内核 → `-ENOTTY`/版本不符 → 暂停采样 + `status.available=false`（成对升级）。
2. **GET/stride**：`getbuf` 按新 `sizeof(struct zte_sqm_audit_get)`=11212 分配，GET 数组按 175 B stride 解析；cursor/批量逻辑不变。
3. **UPDATE 消费**：poll 线程遇到 `action==ACT_UPDATE` **不入用户环**，按 `ref_seq` 调 `zam_ring_apply_update()` 回填原记录：`bytes = rec.ts_ns`（UPDATE 的 ts_ns 复用为流总字节）、`pkts = rec.pkts`；命中计 `update_hits`，原记录已覆盖/未命中计 `update_missed` 并忽略；UPDATE 记录的 kernel seq 照常推进 GET 游标。
4. **与 connections join 共存**：ring 记录新增 `bytes_src`（0 none/1 connections/2 UPDATE）；UPDATE 置 2，后续 `zam_ring_update_flow()`/pending retry 的 connections 快照**不再覆盖**（UPDATE 优先、精确）；先 join 后 UPDATE 时 UPDATE 覆盖 join 值。
5. **list/CSV/export**：均读 ring 记录，UPDATE 后立即可见；`status.ring` 增加 `update_hits/update_missed`。
6. **persistence JSONL**：已被写入历史文件的记录若随后收到 UPDATE，daemon 把更正项排队（poll 线程→持久化线程，256 项上限），持久化线程在已写入（`seq <= cursor`）后追加更正行 `{"seq":..,"bytes":..,"pkts":..,"action":"update","time":..}`；离线分析按 seq 取最后一行合并。未写入的新记录直接用合并后的 totals 落盘。
7. **测试/编译**：selftest 新增 `uapi v4: UPDATE records merge bytes/pkts`（ABI v4 布局/INFO 兼容、命中/未命中/覆盖、join 优先级、list JSON/CSV、持久化更正行）；`--selftest` **568/0**、单测 **171/0**、`test-daemon.sh` **77 PASS**、ASan 干净；`make clean/compile` 0 error/0 warning、apk **92,978 B**、strip **234,344 B**、严格 `-Werror` 链接 **226,296 B**；E:/WSL 一致。
8. **设备复验**（未执行）：刷机后 `ubus call zte.audit status` 看 `ring.update_hits/update_missed` 增长；`list` 记录 `bytes/pkts` 在流结束后应为非零精确值；`persist=1` 时历史 JSONL 可看到 update 更正行；旧 v3 固件应显示 ABI mismatch 并暂停采样。

---

## 8. W32 内核安全重做（task-55，2026-12-12 12:xx）

### 8.1 根因修正：v4 不是 boot 失败原因

W30 的紧急回退（见 [`20-boot-safety-review.md`](20-boot-safety-review.md)）是在**没有串口日志**的情况下按“最可疑的 shutdown 新代码”做的保守处置。后续实机定位确认：boot 失败真因是 **zte-audit 的持久化代码 `mkdir_p` 把 `/etc` chmod 0700**，导致 ubusd（ubus 用户）无法遍历 `/etc`，procd 卡在 `- ubus -`；该 bug 已修复并实机验证，与内核 740/741 无关。

W30 的回退仍是必要的（它顺带补上了 v3 的 3 处 RCU 读侧缺失，见报告 20 §2），现在在本 v3+加固基线上**重新实现安全的 ABI v4**。

### 8.2 与原 v4（W26）的关键差异

| 关注点 | 原 v4（已废弃） | W32 安全重做 |
|---|---|---|
| `flow_offload_free()` → hook | 直接调用，无 RCU 读锁 | **`rcu_read_lock(); nf_flow_sqm_flow_destroy(flow); rcu_read_unlock();`**（core.c） |
| `net->ft.sqm` 获取 | `rcu_dereference_raw()` | **`rcu_dereference()`**，且 `!sqm`/`audit_teardown`/审计关立即返回 |
| 重建原记录 identity | 在 flow-free 时调用 `nf_sqm_tuple_egress_is_wan()`（netdev 解析）+ `nf_sqm_extract_endpoints_ct()`（ct tuple 解析） | **push 时**把 5 元组/端口/family/l4proto/engine/mac/mac_slot/seq 存入 mark 表；flow-free 只做 mark 查找，**不访问 netdev/rtnl、不解析 ct tuple、不睡眠** |
| mark 表生命周期 | 普通指针，随 ring `kvfree`，无 RCU 语义 | `struct nf_sqm_audit_mark __rcu *`；随审计环懒分配；`rcu_assign_pointer` 发布；SET 关闭/free_net **先 `synchronize_rcu()` 再 `kvfree`**；`mark_save/take` 用 `rcu_dereference`（调用者均在 RCU 读侧） |
| netns 退出 | 仅 `rcu_assign_pointer(NULL)` + sync | 额外 `WRITE_ONCE(sqm->audit_teardown, true)` 后再置 NULL/sync；`nf_sqm_audit_ring_free()` 同时释放 ring+marks（在全局 sync 之后） |
| 每流条数 | mark_take 清零 | 不变（take-and-clear，最多 1 条/流） |
| 关闭开销 | mask 读 | 不变：`net->ft.sqm` 指针 + mask 读，无分配/无锁 |
| 计数来源 | `flow->sqm_bytes/pkts` + ct acct 兜底 | 不变（原子读，无 netdev；ct acct 仅 totals 全 0 时回退） |

### 8.3 安全性论证（针对 W30 复查清单逐条）

1. **UAF vs `nf_flow_sqm_free_net()`**：hook 全程处于 `rcu_read_lock()` 内；free_net 先置 `audit_teardown`，再 `rcu_assign_pointer(NULL)`，`synchronize_rcu()` 之后才 `cancel_work_sync()` + `ring_free()`。RCU 读侧未完成前不会释放 → sqm/ring/marks 不会被 hook 访问到已释放内存。
2. **UAF vs 用户态 SET 关闭**：SET 关闭先把 mask 写 0（hook 见到即返回），然后 `rcu_assign_pointer(NULL)` + `synchronize_rcu()` + `kvfree(ring/sring/marks)`；hook 是 RCU 读侧，`synchronize_rcu()` 会等待其完成 → 不会 push 到已释放环。
3. **shutdown/teardown 上下文**：hook 只做 RCU 解引用、`READ_ONCE`、`spin_lock_bh`（mark/ring）、`atomic64_read`、`nf_conn_acct_find`（ext 读）、`memcpy`/ring 写；**无 netdev/rtnl/睡眠/分配**。`flow_offload_free()` 的 workqueue/netns 清理上下文均安全。
4. **锁序**：`rcu_read_lock`（外层）→ `spin_lock_bh(sqm->ct_tags_lock / ring->lock)`；与既有的 `sqm->lock → flow->hw_lock` 无交叉；无「等锁 vs 等 RCU」死锁路径（所有释放路径先离开 RCU 读侧再 `synchronize_rcu`？——free_net 在进程上下文执行，无 RCU 读锁；SET 关闭在 ioctl 进程上下文，无 RCU 读锁，故等待安全）。
5. **零开销**：审计关闭 → 每流 free 仅 `nf_ct_net` + `rcu_dereference` + mask 读；mark 表/环在关闭时为 NULL。无审计记录的流 → mark 表查找 miss 即返回。
6. **更新记录完整性**：UPDATE 记录与普通记录同一环形 push（`ZTE_SQM_AUDIT_ACT_UPDATE`，`ts_ns=bytes`、`pkts=pkts`、`ref_seq=原 seq`、domain 空、tuple/mac/engine 同原记录）；最多 1 条/流。

### 8.4 ABI（与 W2 daemon 已适配的 §7 完全一致）

| 项 | 值 |
|---|---|
| `sizeof(struct zte_sqm_audit_rec)` | **175 B**（`ref_seq@167`、`pkts@171`；packed） |
| 环槽 | 176 B（不变；4096×176=704 KiB，懒分配） |
| `sizeof(struct zte_sqm_audit_get)` | **11 212 B**（`_IOC_SIZE(GET)`） |
| INFO | 28 B，`abi_version=4`（`sample_slots/sample_size` 保留） |
| action | 新增 `ZTE_SQM_AUDIT_ACT_UPDATE = 3` |
| cfg | 16 B（`enable_mask/sample_len/quic_pkts/reserved`），0x0c..0x0f 不变 |
| QUIC 采样 | 不变（1462 B sample / GET_SAMPLE 11 720 B） |

### 8.5 验证

- host uapi 布局（gcc `-std=gnu11 -Wall -Wextra`）：`rec=175 / get=11212 / info=28 / sample=1462 / abi=4 / ref_seq=167 / pkts=171`，全部 `_Static_assert` 通过。
- `make target/linux/prepare QUILT= V=s`：**exit 0**，93 个补丁全部 plaintext 应用（92 个本树 + 另一任务的 742-tun-rcu），`offset|fuzz|FAILED|reversed` = **0**（首次运行遇到 WSL 并发/IO 导致的 tar 解包瞬时失败，重跑即 0 错误）；5 个文件应用后与编辑参考逐字节一致；740/741 反向 dry-run 均 OK，`git apply --check` 均 OK。
- `make target/linux/compile V=s -j12`：**exit 0**、error=0、undefined=0、内核源码 warning=0（仅 3 条既有 package feeds 依赖告警）；`time: target/linux/compile#4317.06#389.06#409.60`（墙钟 ≈410 s）。
  - `nf_flow_table.ko` 1 513 448 B（`.text 144 163`，较 v3+加固 +13 536 B / `.text` +1 288 B）
  - `nf_flow_table_sqm.o` 661 256 B（`.text 88 167`）
  - `fnoffload.ko` 647 472 B、`vmlinux` 96 625 000 B —— **不变**
  - 新符号：`nf_flow_sqm_flow_destroy` 592 B（导出，core 钩子调用）、`nf_sqm_audit_push_flow.isra.0` 1 496 B（含 mark_save 内联）；`nf_flow_sqm_observe`/`enforce_l7` 的 W30 RCU 包装保留。
- prepare 共 **93** 个补丁全部 plaintext 应用（92 个本树 + 另一个任务的 742-tun-rcu），`offset|fuzz|FAILED|reversed` = 0。
- 补丁：`740` 64 219 B / 32 hunk / md5 `eec98d3226dcdf8c828b174eb5cec92c`；`741` 10 912 B / 2 hunk / md5 `b551153c8cc5abb1ea17e0f07dd0831e`；WSL 与 E: md5 一致，E: HEAD `18d516656e` 下为工作区未提交修改。

### 8.6 限制（需刷机复验）

1. 未做真机验证（lead 要求先收敛代码）：需刷机后确认 `ring.update_hits` 增长、`list` 的 `bytes/pkts` 在流结束后精确、多次 `reboot` 稳定。
2. UPDATE 记录不携带 VLAN（mark 表未存 vlan，push 时 skb=NULL → 0）；不影响 5 元组匹配。
3. `pkts` 为 u32（42.9 亿包以上回绕；bytes 为 u64）。
4. 只有产生过审计记录的流才有 UPDATE；UPDATE 也可能被 4096 环覆盖（daemon 有 `update_missed` 计数）。
5. HW final stats 时序依赖 `flow_offload_work_del()` 先 `flow_offload_stats_account()` 再 `flow_offload_free()`；异常路径 totals 可能偏小，ct acct 仅在 totals 全 0 时兜底。
6. `nf_sqm_audit_flow_totals()` 的 ct acct 回退读 `flow->ct` 的扩展（ct 引用由 flow 持有，`nf_ct_put` 在 `flow_offload_free_rcu` 中更晚执行；hook 内安全）。

## 9. 实机最终验证（SG350H，ABI v4）

- 固件：`zwrt-audit-sg350h-final.bin`（sha256 `7e42e6e342ca5b4131eda1abc4dde3489a795d66dfcf3a19d4f5a55bb2eb418d`）
- `ubus call zte.audit status`：`available=true`、`version=1.0-r1`、`ring.update_hits` 随真实转发流增长（本次 64，历史峰值 199），`update_missed=0`。
- `ubus call zte.audit list`：flow-end 后 `bytes/pkts` 非 0（例如 tcp 443 记录 `bytes=412/pkts=4`），UPDATE 按 `ref_seq` 回填正确。
- 持久化历史中的 UPDATE 更正行带 `"action":"update"`，与原始记录按 `seq`+`run` 合并；`run` 字段区分 ring/daemon 重启后的新 seq 代。
- 结论：每流 bytes/pkts 精度（ABI v4）实机验证通过。
