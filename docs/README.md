# ZWRT 文档目录

**简体中文** | [English](README.en.md) · [返回项目首页](../README.md)

本目录按用途分为五个子目录，收录刷机教程、编译说明、排障手册、硬件加速架构与新机型开发规范：

| 目录 | 文档入口 | 主要内容 |
| :--- | :--- | :--- |
| **`flashing/`** | [刷机安全须知与机型刷机总表](flashing/README.md) ([English](flashing/README.en.md))<br>各单机型 `ttl-flash-*.md` 与 [`sr7420.md`](flashing/sr7420.md) | 3.3V TTL 串口接线注意事项、5 种分区引导方式对比，以及各机型的具体刷入与救砖步骤 |
| **`build-and-packages/`** | [编译指南](build-and-packages/build-guide.md) ([English](build-and-packages/build-guide.en.md))<br>[内置软件包与插件说明](build-and-packages/packages-matrix.md) ([English](build-and-packages/packages-matrix.en.md)) | Linux 编译环境准备、3 行最小配置编译方法、`SR7420` 外部打包参数、默认驱动与可选 LuCI 插件列表 |
| **`diagnostics/`** | [硬件自检、常见排障与提单指南](diagnostics/selftest-and-troubleshooting.md) ([English](diagnostics/selftest-and-troubleshooting.en.md)) | `zwrt-ppu-selftest` 10 域自检与 `nnp_direct_ft_selftest.sh` 说明、光口/桥接/无线/流控排查方法，以及提单脱敏须知 |
| **`architecture/`** | **[NNP 架构对比、SDT 表清单与外挂指令槽开发](architecture/nnp-architecture-and-ext-hooks.md)** ([English](architecture/nnp-architecture-and-ext-hooks.en.md))<br>**[NNP 外挂指令槽使用总表与申请表](architecture/nnp-ext-hooks-slot-ledger.md)** ([English](architecture/nnp-ext-hooks-slot-ledger.en.md)) | NNP vs OEM 全维度对比、当前全部 SDT/DDR 表项与 12 特性位、`nnp_ext_api.h` 外挂指令槽开发、现网槽位总表与社区 PR 申请规范 |
| **`development/`** | [新机型适配与 PR 提交规范](development/new-device-and-pr-guide.md) ([English](development/new-device-and-pr-guide.en.md)) | 适配新光猫前需采集的 10 项原厂硬件参数、`.dts + .mk` 编写模板、内核补丁 `0-offset` 要求与微码修改规范 |
| **上海电信 IPTV** | [上海电信 A+B 双平面 IPTV 配置](iptv-shanghai.md) ([English](iptv-shanghai.en.md)) | A+B 混合口桥接拓扑（VLAN 1 未标记 + VLAN 85 标记）、插件预设值与 Option 125 自动注入、验证与排障 |

## 常用入口

- **确认机型支持情况与能否刷入闪存**：见首页 [支持机型与适配状态](../README.md#支持机型与适配状态)
- **首次拆机接 TTL 刷入固件**：请先阅读 [`flashing/README.md`](flashing/README.md) 顶部的五条安全红线
- **遇到问题需要提交 GitHub Issue**：请按 [`diagnostics/selftest-and-troubleshooting.md`](diagnostics/selftest-and-troubleshooting.md) 附上 `zwrt-ppu-selftest --all --json` 输出
- **准备适配新机型或提交代码 PR**：请先阅读 [`development/new-device-and-pr-guide.md`](development/new-device-and-pr-guide.md)
- **配置上海电信 A/B 双平面机顶盒**：见 [上海电信 A+B 双平面 IPTV 配置](iptv-shanghai.md)
