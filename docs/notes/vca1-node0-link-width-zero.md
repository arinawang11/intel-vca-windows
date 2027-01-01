---
name: vca1-node0-link-width-zero
description: "链路状态寄存器在 0x3f078/0x3d078 不是 0x3e078；0x00010000=gen1 x0 是真 LINK DOWN；VCA2 不是健康对照"
metadata:
  node_type: memory
  type: project
  originSessionId: 175cf619-7b92-4a9e-9f2f-a1626de497b4
  modified: 2026-11-16T09:40:55.348Z
---

2026-11-16 实测重定。**此前两条结论都是错的**，已推翻。

## 错在哪

1. **读错了寄存器地址。** 驱动读链路用的是 `mmio_link_offset + 0x78`
   （`plx_device.h:196-200` + `plx_main.c:952-953`），`mmio_link_offset` =
   **`0x3f000`（node0/node2）/ `0x3d000`（node1）**。所以真寄存器是
   **`0x3F078` / `0x3D078`**，不是我一直读的 `0x3E078`。
2. **把 VCA2 当健康对照。** VCA2 三节点 `SPAD[2]` 全 0、`0x3F078` 全
   `0x00010000`，且 GPIO 一度读 `0x00000000`（CARD_RESET=0，整卡按在复位里）。
   它不是健康卡，不能当基准。

## 正确解码（`plx_hw.h:126-131`）

`gen=(v&0xF0000)>>16`、`width=(v&0x1F00000)>>20`；
`plx_check_node_link_state()`（`plx_main.c:782-800`）要求 **gen3 且 width≠0**，
否则判 `Link down`。

| 节点 | `0x3F078`/`0x3D078` | 含义 |
|---|---|---|
| VCA1 node0 | `0x00010000` | gen1 **x0 → LINK DOWN** |
| VCA1 node1 | `0x00010000` | gen1 **x0 → LINK DOWN** |
| VCA1 node2 | `0x00430000` | **gen3 x4 → LINK UP**（VCA1 正好 4 lane/节点） |
| VCA2 三节点 | `0x00010000` | 全 DOWN |

**`0x00010000` 不是"空闲值"，是链路从未训练。**

## 因果链（这才是"理由"）

节点 CPU 跑 BIOS → BIOS 初始化自身 root complex → PCIe 链路训练 →
该窗口 BAR0 被赋值。node2 全绿（gen3 x4 + BAR0=`0xa7900000`）；
node0/node1 停在 gen1 x0 + BAR0=0，是**"CPU 没执行固件"的下游表现**，
不是独立的链路硬件故障。

## 已排除的判据

- `0x61C`（`MV_STRAPS_GPIO`，号称板号 strap）**不可用**：六节点里只有
  VCA2 node2 读出 `0x00000e73`，其余全 0 —— 是窗口别名，不是稳定 strap。
- `SPAD[5]` 在协议 0.4 下是 **GOLD_IMAGE 标志**（node2=`0x1`），
  旧工具 `vca_lbphand.c:311-325` 把它当 DDR 大小，读到 1 就误判
  "memory training 未完成"。node0/node1 读 0 只代表**不可读**（节点 DOWN）。
- `PCI_SLOT(devfn)` 在本机**六节点全为 0**（都在 device 0/fn 0），
  所以 spec 给的 slot=8/9 不是从 devfn 来的；node2 写 slot=8 或 0 都保持
  但不 ack，**slot 不是阻塞点**。
- `SPAD[0]/[1]` 六节点都已发布有效 bootparam 地址，排除"host 未启动协议"。

## 当前唯一未排除的物理层原因

Intel VCA2 硬件指南 5.1（`refs/vca2-hardware-user-guide.txt:937-944`）：
**每个 CPU 至少一条 DIMM；单条时必须插 DIMM Slot A；必须从 A 槽开始。**
单条插 B 槽 → 内存训练失败 → 不取指 → 链路不训练 → SPAD 恒 0。
这与全部现象精确吻合，且是**任何主机侧寄存器操作在原理上都无法触及的层**。
用户已重插内存，但插在哪个槽尚未确认。

**How to apply:** 判断 VCA 节点死活：读 `0x3F078`/`0x3D078`（不是 `0x3E078`）
看是否 gen3 且 width≠0；再用 peer config header 的 BAR0 复核。
两卡同时不启动时，先查 DIMM 是否在 A 槽、AUX 12V 是否接全，再动寄存器。
参见 [[vca1-jumper-short-fake-death]]、[[vca1-lbp-handshake-slot-id]]。
