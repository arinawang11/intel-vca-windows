---
name: vca1-node0-firmware-never-starts
description: VCA1 node0 固件不启动：18 项主机侧手段穷尽全无效，链路停在 gen1 x0；DIMM 槽位与 AUX 供电是唯一未排除层
metadata:
  node_type: memory
  type: project
  originSessionId: 175cf619-7b92-4a9e-9f2f-a1626de497b4
  modified: 2026-11-16T09:41:33.082Z
---

2026-11-16 实测：VCA1 node0/node1 的**固件从未运行**，但 PCI 通路完全健康。

## 已证明正常的项

| 项 | 证据 |
|---|---|
| PCI 配置 | `command 0x100106`（memory + bus master），BAR0 len `0x40000`，BAR2 len `0x40000000` |
| BAR sizing | 写全 F 回读 `0xFFFC0000` → 孔径 256 KiB，与 node2 一致 |
| 地址空间可写 | `command`→`0x00100144`、`BAR0`→`0xa7800000` 均写入保持 |
| SPAD 读写 | `wspad` 回读一致；`SPAD[0]/[1]` 已发布有效 bootparam 地址 |
| GPIO 位 | bit0/1/4/5/6/7/11 可写且保持（[[vca1-gpio-writable-all-bits]]） |
| PnP 状态 | `Status = OK` |

## 关键判据：链路寄存器（`0x3F078` / `0x3D078`）

驱动要求 **gen3 且 width≠0**（`plx_check_node_link_state`，`plx_main.c:782-800`）。

| 节点 | 值 | 含义 |
|---|---|---|
| node0/node1 | `0x00010000` | gen1 **x0 → LINK DOWN** |
| node2 | `0x00430000` | **gen3 x4 → UP** |

这与 peer BAR0（node2 `0xa7900000` vs node0/1 `0`）一致：
**"CPU 没执行固件"是因，链路不训练是果。**

## 已穷尽且全部无效的手段（18 项）

1. 逐节点 CPU 复位 bit1：断言 50/500/2000 ms → SPAD[2] 恒 0
2. 干净断电上电（bit9 拉低 5.2 s）→ 无效
3. `vca_pulse` 原时序（5208 + 208 ms）→ 无效
4. 驱动 `IOCTL_VCA_RESET_NODE`（24 ms）→ 返回成功、无效果
5. 整卡 CARD_RESET bit7（200 ms，观察 300 s）→ node2 完全不变
6. GOLD 恢复镜像（清 bit4 → 复位 → 观察 300 s）→ 无效
7. 写 `command = 0x00100144` → 保持但 SPAD[2] 仍 0
8. BAR0/BAR2 赋值（`0xa7800000`/`0xa7840000`）→ 保持但 180 s 无启动，已回滚
9. `Disable-PnpDevice`/`Enable-PnpDevice` + 60 s → width 始终 0
10. 用户重插 DIMM → 无变化
11–18. 其余组合复位/供电/GOLD 变体

**2026-11-16 新增第 18 项**：脉冲 node0 复位 bit1 后**采样链路寄存器**
（而非 SPAD）90 s —— 仍 `0x00010000` gen1 x0，纹丝不动。
GPIO 位操作精确（`0x0FFF→0x0FFD→0x0FFF`），排除位操作本身出错。

## 唯一未排除层：物理供电与 DIMM 槽位

Intel VCA2 硬件指南 5.1（`refs/vca2-hardware-user-guide.txt:937-944`）硬性要求：
**每个 CPU 至少一条 DIMM；单条时必须插 DIMM Slot A；必须从 A 槽开始。**
单条插 B 槽 → 内存训练失败 → 不取指 → 链路不训练 → SPAD 恒 0。
这与全部现象精确吻合，且**任何主机侧寄存器操作在原理上都无法触及**。

指南 4.x 同时说明整卡功耗 235 W，仅靠 PCIe 插槽的 75 W 不够，
**必须接 2x3（75 W）+ 2x4（150 W）12 V AUX 供电**。缺一路时部分节点不启动
是预期表现。

**How to apply:** 再遇 VCA 节点不启动，**先确认 DIMM 在 A 槽、AUX 12V 接全**，
再动寄存器。判活读 `0x3F078`/`0x3D078`（不是 `0x3E078`），见
[[vca1-node0-link-width-zero]]。不要重复上述 18 项。
相关：[[vca1-jumper-short-fake-death]]、[[vca1-lbp-handshake-slot-id]]、
[[vca1-spad5-is-gold-flag-not-ddr]]。
