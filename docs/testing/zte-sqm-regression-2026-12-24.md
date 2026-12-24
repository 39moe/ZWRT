# SQM 企业级回归与稳定性验证记录（2026-12-24）

目标设备：ZTE ZX279133（ImmortalWrt，aarch64），管理地址 `192.168.1.1`。
所有测试均以「零内置规则库/零规则内容」为前提；压力测试使用的 160 条
`stress-*.invalid` 占位规则仅存在于测试期间，未提交仓库并在测试后删除。

## 1. 构建验证

| 命令 | 结果 |
| --- | --- |
| `make package/zte/sqm-npu-policy/compile` | 通过 |
| `make package/zte/luci-app-zte-sqm/compile` | 通过 |
| `node --check .../zte-sqm.js`、ACL JSON 解析 | 通过 |

## 2. 后端 CLI / 审计回滚

| 用例 | 步骤 | 结果 |
| --- | --- | --- |
| 配置变更记录 | `uci set q0_cap_percent=26` → `apply` | `history` 记录 `apply`，差异 `wan.q0_cap_percent 25→26`，快照文件生成 |
| 回滚 | `history-rollback <id>` | 配置恢复 25，新增 `history-rollback` 条目（自带快照可再次回滚） |
| 操作者 | LuCI 执行向导应用/回滚/告警确认 | 审计与告警记录 `actor=root`（经 `--actor=root` 参数）；CLI 无参数为 `local-admin` |
| 告警历史 | `status` 同步缺失 `oaf.db` 告警 → `alerts` → `alerts-ack all` | 条目 `active=true`、`unacked 1→0`、`acked=true`、`acked_by=root`；持久化文件内容正确 |
| 辅助命令 | `metrics`、`status.wan_sections` | 正常输出；告警未在无变化轮询时重复写入 |

## 3. 多 WAN 与容量

临时追加 `config wan 'wan2'`（`enabled=1`、`wan_ifname=lan2`、`upload=10000`、
独立权重）后 `apply`：

* `status.config.wan_sections` 由 1 变为 2；无「多 WAN 未支持」告警。
* `status.shapers` 出现 `lan2 queue=port rate_kbps=10000`，主 `pon` 仍为 92000。
* 删除 `wan2` 并恢复原配置后再次 `apply`：`wan_sections=1`，`lan2` 过期整形器
  被清理，主实例速率与权重保持不变。
* 流控桶容量字段 `cap_buckets/cap_buckets_max`、≥80% 告警逻辑与总览容量展示已
  接入；本次真机空闲状态为 `0/1024`。

## 4. 自动化前端回归（`tests/e2e_sqm.py`）

执行：

```sh
ROUTER_PASS=*** python3 package/zte/luci-app-zte-sqm/tests/e2e_sqm.py --mutate --alerts-ack --drill
```

结果：`E2E PASS (mutate=True, alerts_ack=True, drill=True)`

覆盖并通过：

* 登录与 SQM 页面加载，0 个真实控制台错误（已清除登录前主页 RPC 噪声）。
* 8 个页签语义角色 `role=tab`/`aria-selected`，键盘 Enter 激活变更审计。
* 配置向导：清空限速触发校验错误；1000/100 Mbps 计算得到 940000/92000；
  修改限速并应用后关闭弹窗。
* 变更审计：保存并应用条目出现差异；取消回滚不改配置；确认回滚后新增回滚
  条目，配置与表单字段恢复原值。
* 告警历史：页面渲染告警卡片，全部确认后提示「已确认全部告警」并持久化。
* 演习回放：捕获当前快照成功（浏览器本地，不写设备 UCI）。
* 响应式：审计/总览在 1280、1080、760 宽度均无页面级横向溢出。
* 术语表 `<details>` 存在且可展开。

另以暗色配色与 390×844 移动视口人工检查审计页：文本可读、无横向溢出、
0 控制台错误。

## 5. 队列划分 + 合成规则长稳采样

1. 临时写入 160 条 `domain stress-XXXX.invalid @qN` 占位规则到
   `/etc/sqm-npu/custom_oaf.cfg`（不含任何第三方规则内容），`apply` 后状态：
   `domain_rules=160`、`queue_split=true`。
2. 设备端每 3 秒执行一次 `sqm-npu-ctl status`，持续 60 轮（约 180 秒），期间从
   主机每 1–2 秒 ping 管理地址，并每轮检查 `sqm-npu-autorate` 存活与可用内存。
3. 结果：

```text
STRESS iterations=60 status_fail=0 available_ok=60 queue_split_ok=60
       autorate_ok=60 min_mem_avail_kb=291452 policy_gen_min=142 policy_gen_max=142
```

即 180 秒内 0 次状态失败、队列划分持续生效（60/60）、autorate 实例持续存活、
最小可用内存约 291 MB（无异常下降）、策略代次稳定无抖动。测试后已恢复原始
`custom_oaf.cfg`、`/etc/config/sqm-npu` 及原始二进制/前端/ACL，并清理测试生成的
审计/告警/快照文件；恢复后校验 `queue_split=false`、`domain_rules=0`、
`wan_sections=1`、整形器恢复 92000/940000 kbps。

## 6. 设备状态恢复

测试结束已在路由器上恢复：

* `/usr/sbin/sqm-npu-ctl`（原始 SHA-256 `eb3d635c...`）
* `/www/luci-static/resources/view/network/zte-sqm.js`（原始 `d56234a2...`）
* `/usr/share/rpcd/acl.d/luci-app-zte-sqm.json`（原始 `53ab757f...`）
* `/etc/config/sqm-npu` 与 `/etc/sqm-npu/custom_oaf.cfg`
* 删除 `/etc/sqm-npu/config-history`、`/etc/sqm-npu/alert-history.tsv` 及临时文件；
  `rpcd` 已重启，硬件整形器读回 `pon=92000 kbit/s`、`wan_dl=940000 kbit/s`。

## 7. 说明与未覆盖项

* 本轮未执行整机 sysupgrade；仅按测试部署/回滚了包内文件。
* 多 WAN 有效附加实例在真机使用未接线的 `lan2` 端口验证了整形器/调度器下发与
  清理；双活跃 WAN 的并发实际吞吐未通过第二物理上行验证。
* 只读账号权限拒绝路径依赖 ACL 配置评审与前端 `hasViewPermission()` 处理，
  未在设备上创建额外受限账号实测。
* 外部 SSO/RADIUS/LDAP 与多租户属于企业环境联调项，不在本包内实现。
