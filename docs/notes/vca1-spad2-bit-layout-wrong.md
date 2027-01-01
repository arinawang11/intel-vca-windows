---
name: vca1-spad2-bit-layout-wrong
description: "SPAD[2] 的低 24 位是 i7_ready 状态位、高 8 位是协议版本，之前记的 0x01=bios_up/0x100=os_ready 全是错的"
metadata:
  node_type: memory
  type: project
  originSessionId: 175cf619-7b92-4a9e-9f2f-a1626de497b4
  modified: 2026-11-17T11:03:18.706Z
---

**`SPAD[2]`（`reg_base + 0xC6C + 8`）不是裸状态字，是 `struct plx_lbp_i7_ready` 位域：低 24 位 `ready`，高 8 位 `version`（`plx_lbp_ifc.h:88-101`）。** 之前记的「`0x000001`=bios_up、`0x000100`=os_ready、`0x000002`=bios_ready」**整张表都是错的**，会直接把活节点判成死节点。

真实位定义（`plx_lbp_ifc.h:39-68`，**全部独立位，不是递增状态值**）：

| 位 | 名称 |
|---|---|
| bit0 `0x1` | `i7_UP` — i7 已上电运行 |
| bit1 `0x2` | `i7_READY` — 握手成功 |
| bit2 `0x4` | `i7_BUSY` |
| bit3 `0x8` | `i7_BOOTING` |
| bit4 `0x10` | `i7_FLASHING` |
| bit5 `0x20` | `i7_DONE` |
| bit6 `0x40` | `i7_UEFI_ERROR` |
| bit7 `0x80` | `i7_GENERAL_ERROR` |
| bit8 `0x100` | `i7_OS_READY` |
| bit9 `0x200` | `i7_NET_DEV_READY` |
| bit13 `0x2000` | `i7_DRV_PROBE_DONE` |
| bit17 `0x20000` | `i7_BOOTING_BLOCK_IO` |
| bit19 `0x80000` | `i7_OS_REBOOTING` |
| bit20 `0x100000` | `i7_AFTER_REBOOT` |
| bit21/22 | `POWER_DOWN` / `POWERING_DOWN` |

**实测解码（2026-11-17）**：唯一活着的 VCA1 node2 读到 `SPAD[2] = 0x04000001` → `ready = 0x000001 = i7_UP`，`version = 0x04` → **LBP 协议 0.4**。也就是说 node2 只到「i7 上电」，**没有握手、没有 BIOS READY、没有 OS**。它通得过 `plx_lbp.c:210` 的 `(ready & ~AFTER_REBOOT) != i7_UP` 检查，不代表它健康。

死节点 node0/node1 的 `SPAD[2] = 0` 才是真的「i7 连 `UP` 都没有」——i7 从未运行。

**同时纠正：`SPAD[5]` 不是 DDR 也不是稳定的 GOLD 标志。** 它是 `DATA_LOW`，只在握手第 4 步前短暂承载 `PLX_GOLD_IMAGE (0x01)`（`plx_lbp_ifc.h:265`），握手时会 CPUID 覆盖。死节点读 0 是因为没跑起来，**不能当「几家镜像」的判据用来解释死因**。

相关：[[vca1-vv-vs-mv-reset-must-differ]]、[[vca1-spad5-is-gold-flag-not-ddr]]、[[vca1-node0-proven-dead]]
