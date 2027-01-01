---
name: vca1-node-window-mapping
description: VCA1 三节点的 MMIO 窗口映射与 reg_base 偏移，node0/node1 共用同一 BAR
metadata:
  node_type: memory
  type: project
  originSessionId: 175cf619-7b92-4a9e-9f2f-a1626de497b4
  modified: 2026-11-16T12:51:00.245Z
---

VCA1（SUBSYS_1002）三个节点的 PCI function 与 BAR 映射（2026-11-16 实测）：

| function | PCI 总线 | BAR0 | reg_base | PDO |
|---|---|---|---|---|
| DEV_2954 (node0) | 177 | 0xe1400000 | 0x3e000 | PCI0318 |
| DEV_2955 (node1) | 178 | 0xe1400000 | 0x3c000 | PCI0319 |
| DEV_2956 (node2) | 181 | **0x00000000** | 0x3e000 | PCI0326 |

**关键**：`DEV_2954` 与 `DEV_2955` 的 BAR0 完全相同（`0xe1400000`），它们是同一颗 PLX 芯片的两个 function，不是两块独立内存。实测 `vca_mmio DEV_2954 ... 0x3E000` 与 `vca_mmio DEV_2955 ... 0x3E000` 都读 `0x29548086`。

`reg_base = 0x3E000 - port_id*0x2000 + link_side*0x1000`（`plx_hw.c:330-333`），由配置空间 `PLX_PORT_ID`（0xC8C）决定。

窗口内偏移解码（同一 BAR 内）：
- `reg_base + 0x000` = 节点头 dev/vendor，node0→0x29548086，node1→0x29558086
- `reg_base + 0x078` = Link Control(low)/Status(high)，gen3 x4 = 0x00430000，DOWN = 0x00010000
- `reg_base + 0xC6C + idx*4` = SPAD[idx]（`plx_hw.c:680/695`）
- **`0x624` = 卡级 GPIO，绝对偏移不加 reg_base**（`plx_hw.c:1046` `plx_mmio_read(&xdev->mmio, GPIO_REG)`）

VCA1 idle GPIO = `0x00000fff`（全部未断言）。注意 `PLX_MV_DEF_GPIO_VAL = 0x7FF` 是 MV 的值，VV 不同。

**坑**：`vca_mmio.exe` 以 `DEV_xxxx&SUBSYS_xxxx` 做子串匹配并取第一个句柄。`DEV_2956&SUBSYS_1002` 的 BAR0=0，读 `0x624` 得 `0`、读 `0x3E000` 仍得 `0x29568086`（因 0x3E000 落在 0xe1400000 BAR 的正确偏移上）。涉及 node2 的读写必须用 `DEV_2956` 但只能信 `0x3E000` 窗口内的值，**不可信 0x624**。

相关：[[vca1-node0-link-width-zero]]、[[vca1-node0-firmware-never-starts]]、[[vca1-gpio-writable-all-bits]]
