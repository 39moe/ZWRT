# ZWRT 自检接口、分域故障排查与 Issue 提交指南

**简体中文** | [English](selftest-and-troubleshooting.en.md) · [返回项目首页](../../README.md) · [文档目录](../README.md)

ZWRT `nnp` 分支在所有 `ZX279133` / `ZX279132` 固件中内置了一站式 **NNP 硬件自检命令 `/usr/sbin/zwrt-ppu-selftest`** 与 7 包解耦专项诊断 CLI。**提交任何故障 Issue 前，请务必先在设备 SSH 终端执行下述自检与采集命令。**

---

## 一、核心必跑一键自检接口：`zwrt-ppu-selftest`

`zwrt-ppu-selftest` 会自动识别当前设备硬件画像（`ZX279133 / ZX279132`、`DSA / 直连光猫 / ZX279201 伴随桥`、`0-WOE / mt76 / ath12k`、`PON`、`USB`、`BTTL SEC`），并逐域输出 `PASS / FAIL / SKIP` 判定：

```bash
# 1. 全量自检（提 Issue 必跑：覆盖 10 大 NNP 加速域 + 网关流量探测 + SQM 策略重载自检）
zwrt-ppu-selftest --all

# 2. 结构化单行 JSON 汇总（提 Issue 必贴！与 --all 组合输出完整探测报告）
zwrt-ppu-selftest --all --json

# 3. 三层直通流表门禁脚本（6 项检查：L1.1/L1.2/L2.1/L2.2/L3.1/L4.1；含 WED 预期 PASS=6 FAIL=0，无 WED 预期 PASS=5 SKIP=1）
/usr/sbin/nnp_direct_ft_selftest.sh

# 4. 其他专项参数：
zwrt-ppu-selftest --quick         # 纯只读毫秒级巡检（不发探测包、不触发 SQM 重载，适合业务高峰期采样）
zwrt-ppu-selftest --json          # 单独执行等同 --quick --json（纯只读 JSON 输出）
zwrt-ppu-selftest --live-traffic  # 单独执行网关探测流与 BMU 页池（bmu_free 稳态漂移 == 0）零泄漏审计
zwrt-ppu-selftest --toggle-test   # 单独执行 NPU-SQM 运行期策略重载验证（若已启用 sqm-npu）
```

### `zwrt-ppu-selftest` 10 大测试域判定基准

| 测试域编号与名称 | 核验内容与预期通过条件 |
| :--- | :--- |
| **`1.nnp-core-cdev`** | 校验 `nnp` 内核模块、`/dev/nnp` 字符设备、`/sys/kernel/debug/nnp/` 17 个诊断节点、`nnp-ctl` 可读性及 `nnp.bin` 加载就绪状态（`fw_loaded=1`, `hw_ready=1`, `chip`, `end_pc`, `feat`） |
| **`2.v2-wifi-woe`** | 校验 `/sys/kernel/debug/nnp/woe` 状态：`0-WOE` 无无线机型要求 `ops=none`、`enabled=0`、`hw_stas=0`；`mt76` / `ath12k` 机型校验 `kmod-zte-nnp-wed` 无线卸载回调与活跃 STA 计数 |
| **`3.v2-wanid-encaplimit`** | 校验 `/sys/kernel/debug/nnp/wanid` 中 WAN 端口掩码、PPPoE/ACL 门控状态，以及 `4in6` 隧道 `encaplimit ignore` 配置 |
| **`4.v2-bmu-tm-flows`** | 校验 `/sys/kernel/debug/nnp/{tm,flows,hw_snapshot,me_stats}` 中 DDR/ZCAM 硬件流表与 BMU 空闲页池水位（`bmu_free >= 7968` 且稳态漂移 `delta == 0`） |
| **`5.v2-pon-omci-serdes`** | 校验 `/dev/zte-pon`、`/sys/kernel/debug/nnp/{pon_status,pon_hw_regs}`、SerDes 状态与 OMCI RX/TX 零 FIFO 阻塞（纯以太路由自动标 `SKIP`） |
| **`6.v2-l2br-fttr-ports`** | 校验 `RTL8372N` DSA 硬件桥卸载或直连 GE + `/sys/kernel/debug/nnp/{l2br,fttr_fdb}` 二层 FDB 与 FTTR 节点状态 |
| **`7.v2-sqm-qos-userland`** | 校验 `/sys/kernel/debug/nnp/{qos,sqm}`、`SDT 26` PLCR/DSCP 状态与 6 个核心独立用户态 ELF 完整性（含独立 `/usr/sbin/zte-client-limits`） |
| **`8.v2-ext-hooks-tun`** | 校验 `/sys/kernel/debug/nnp/ext_hooks`（`ready=1`, `pool=[4096..8176)`, `free_slots/4080`, `active`）以及 `wiretap`、`vxlan`、`fakeip` 硬件分流状态 |
| **`9.v2-usb-sec-periph`** | 校验 `/sys/kernel/debug/nnp/usb`、`/dev/zx279133-sec`、`/proc/crypto` BTTL SEC 硬件加解密引擎与 `/dev/peripheral` 状态 |
| **`10.flowtable-hw-share`** | 联合 `/sys/kernel/debug/nnp/ft_stats` 与 `/proc/net/nf_flowtable_summary` 审计硬件流表卸载占比与异常隔离计数（`quarantined > 0` 判 `FAIL`；系统空闲或无活跃硬件流时自动标 `SKIP`） |

---

## 二、分模块专项 CLI 与 DebugFS 诊断速查表

| 故障类别 | 专用 CLI 测试命令 | 内核 DebugFS / 状态节点 |
| :--- | :--- | :--- |
| **NNP 核心状态 / 表项 / 外挂指令槽** | `zwrt-ppu-selftest --quick`<br>`nnp-ctl status` / `nnp-ctl hw-snapshot` | `/sys/kernel/debug/nnp/status`<br>`/sys/kernel/debug/nnp/tables`<br>`/sys/kernel/debug/nnp/ext_hooks`<br>`/sys/kernel/debug/nnp/me_stats` |
| **PON 光口注册 / O5 状态 / 光校准** | `zte-ponctl status`、`zte-ponctl status --json`<br>`zte-ponctl ddm`（光功率/温度/偏置电流）<br>`zte-ponctl datapath`、`zte-ponctl omci-dump`<br>`zte-pon-calibrate`（独立 BOSA 校准器）<br>`zte-onu-diag snapshot`（打印现场快照，**需手动脱敏**）<br>*(`ZX279131` 机型使用 `zx279131-pon-tools` 对应命令)* | `/sys/kernel/debug/nnp/pon_status`<br>`/sys/kernel/debug/nnp/pon_hw_regs`<br>`/tmp/run/zte-pon-calib.state` |
| **纯二层光猫桥 / IPTV / FTTR 伴随桥** | `zte-ponctl l2br --json`<br>`zte-onu-bridge-test`<br>`zte-miniolt-ctl` / `zte-fttrd` 状态 | `/sys/kernel/debug/nnp/l2br`<br>`/sys/kernel/debug/nnp/fttr_fdb`<br>`/sys/bus/spi/drivers/zx279201/*` |
| **WAN/LAN 映射 / 硬件流表 / `SE_STAT 0x1d`** | `/usr/libexec/zx279133-wan-ports` | `/sys/kernel/debug/nnp/wanid`<br>`/sys/kernel/debug/nnp/ft_stats`<br>`/sys/kernel/debug/nnp/flows`<br>`/sys/kernel/debug/nnp/tm`<br>`/proc/net/nf_flowtable_summary`<br>`/proc/net/nf_flowtable_clients` |
| **Wi-Fi 6 (`mt76`) / Wi-Fi 7 (`ath12k` / `mt7996e`) 无线卸载** | `iw dev`、`lspci` | `/sys/kernel/debug/nnp/woe`<br>`/sys/kernel/debug/zte_nnp_wed/status`<br>`/sys/kernel/debug/zte_nnp_wed/conservation_check`<br>`/sys/kernel/debug/zte_nnp_wed/mlo_ba_table` |
| **NPU Smart SQM / 单机限速** | `sqm-npu-ctl status`、`sqm-npu-ctl connections`<br>`npu-qos status`<br>`zte-client-limits list` | `/dev/nnp` 控制面遥测<br>`/sys/kernel/debug/nnp/qos`<br>`/sys/kernel/debug/nnp/sqm` |
| **TUN 透明代理（Prism / Mihomo / Sing-box）** | `zwrt-ppu-selftest --quick` | `/sys/module/tun`（`kmod-npu-tun`）<br>`/sys/kernel/debug/nnp/xlate_flows` |
| **USB 卸载 & BTTL SEC 硬件加解密** | `zx-sec-ctl` | `/sys/kernel/debug/nnp/usb`<br>`grep zx279133 /proc/crypto` |
| **双分区槽位查询与切换（SR1010 / SR7420）** | `zte-fwslot status` / `zte-fwslot info -j` | `/proc/mtd` |

---

## 三、LuCI / rpcd 运行态故障：`RPCError ... luci/getFeatures ... -32000: Object not found`

页面出现 `RPC call to luci/getFeatures failed with error -32000: Object not found`，通常不是 LuCI 前端或主题损坏，而是后端 `rpcd` 没有向 `ubus` 注册 `luci` 对象，或 `rpcd` 已退出并陷入 procd crash loop。按以下顺序检查：

```bash
ps w | grep '[r]pcd'                 # 应只有一条由 procd 托管的 /sbin/rpcd 实例
ubus list | grep '^luci'             # 应包含 luci、luci-rpc 及已安装插件对象
logread | grep -E 'procd.*rpcd|rpcd' | tail -n 50
ubus call luci getFeatures           # 正常返回 features JSON
```

若 `ps` 中出现多个 `/sbin/rpcd`，先清理手动启动的实例，再由 procd 重启托管实例：

```bash
/etc/init.d/rpcd stop
killall rpcd 2>/dev/null             # 清理残留的手动实例
/etc/init.d/rpcd start
sleep 1
ps w | grep '[r]pcd'
ubus call luci getFeatures
```

说明：

- `rpcd` 只支持 `-s <socket>` 和 `-t <timeout>` 参数；不要用 `/sbin/rpcd -f -l 7` 等方式“调试启动”，它不会进入前台调试模式，而且会在 procd 托管实例之外再启动一个 `rpcd`。
- 多个 `rpcd` 同时注册同名 ubus 对象时，日志会出现 `Unable to register ubus object luci: Invalid argument`（`ubusd` 拒绝重复 object path，返回 `UBUS_STATUS_INVALID_ARGUMENT`）。这是多实例的后果，不要误判为 `/usr/share/rpcd/ucode/luci` 或 `rpcd-mod-luci` 文件损坏。
- 如果恢复单实例后仍反复出现 `Instance rpcd::instance1 ... in a crash loop`，请保留 `logread -e rpcd` 完整日志并提交 Issue。

---

## 四、提交 Issue 必附一键采集命令与隐私脱敏红线

提交 Issue 时请清晰写明 **机型名称、固件 Revision、网络拓扑（如 XG-PON 路由拨号或纯桥接、是否开启 SQM / Prism / Wi-Fi）与稳定复现步骤**，并在故障复现现场执行以下一键采集命令：

```bash
echo "=== 1. Release & Board ==="
cat /etc/os-release
. /etc/openwrt_release 2>/dev/null && echo "rev=$DISTRIB_REVISION target=$DISTRIB_TARGET"
echo "model=$(cat /tmp/sysinfo/model 2>/dev/null) board=$(cat /tmp/sysinfo/board_name 2>/dev/null)"
uname -a

echo "=== 2. NNP 9-Domain Self-Test & DebugFS ==="
if command -v zwrt-ppu-selftest >/dev/null 2>&1; then
  zwrt-ppu-selftest --all
  zwrt-ppu-selftest --all --json
fi
cat /sys/kernel/debug/nnp/status /sys/kernel/debug/nnp/ft_stats /sys/kernel/debug/nnp/ext_hooks 2>/dev/null

echo "=== 3. Kernel Alerts ==="
dmesg | grep -Ei 'zx27913|nnp|npu|ppu|pon|woe|wed|fttr|warn|bug|oops|panic' | tail -n 80
```

> [!CAUTION]
> **隐私脱敏提醒**：公开发帖前请务必检查并打码您的 **光猫 SN、LOID / Password、PPPoE 宽带账号密码、公网 IPv4/IPv6 地址及设备真实 MAC 后三段**。`zte-onu-diag snapshot` 仅打印现场文本快照（**不自动脱敏**），请先自行脱敏后再粘贴；**严禁在公开 Issue 中上传未脱敏的 `parameter tags` 或整机编程器固件备份**。
