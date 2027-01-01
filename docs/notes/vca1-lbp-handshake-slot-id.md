---
name: vca1-lbp-handshake-slot-id
description: SPAD[3] 是四字段联合体；但 slot/port 填 0 也能握手成功，不是 READY 卡住的根因
metadata:
  node_type: memory
  type: project
  originSessionId: 175cf619-7b92-4a9e-9f2f-a1626de497b4
  modified: 2026-11-15T20:49:48.149Z
---

`SPAD[3]` (E5_READY) 是四字段联合体，不是裸状态位（`plx_lbp_e5_ready`, plx_lbp_ifc.h:108-118）：

```
ready:8 | CPUID:8 | pci_slot_id:8 | ntb_port_id:8
```

驱动 `plx_lbp.c:303-308` 填的是**真实值**（`PCI_SLOT(devfn)` 与 `port_id`），而 `vca_lbphand.c:335`
写死 slot=0、port=0。

## 2026-11-16 修正：slot=0 不阻塞握手

原记忆断言「slot=0 导致永远等不到 READY」，**这条被实测推翻**。用未修改的
`vca_lbphand.exe`（slot 硬编码 0）跑 node1/node2，两条都在 1 秒内完成握手：

```
[1] E5_READY = 0x00000001 (WAITING_FOR_IRQ)
[2] i7 is UP
[3] node DDR size = 1 MB        <- 其实是 SPAD[5]=GOLD_IMAGE 被误读
[4] DATA = 0 (CPUID 0)
[5] E5_READY = 0x00000002 (READY)   <- slot=0, port=0
[6] i7 acknowledged READY (0x04000002)
```

另外单独写 slot=0/8/9 三种值，SPAD[2] 都不动。所以 **READY 是否到来与 slot 字段无关**。
之前那批 "[6] timeout" 的真实原因在当时的节点状态（DOWN 或未到 UP），不是 slot。

**Why:** 这条错误结论会让排障者以为必须改工具才能握手，从而放弃直接用官方工具推进；
也解释了为什么"补 slot 后立刻 READY"的表象——当时同时发生了别的事情（节点刚起来）。

**How to apply:** 握手失败先看 `SPAD[2]`：`bit0` 未置位就是节点根本没 UP，与 slot 无关；
`bit1` 未置位而 `bit0` 已置位才需要怀疑协议字段。直接用 `vca_lbphand.exe handshake` 即可，
不需要手写 SPAD[3]。同见 [[vca1-spad5-is-gold-flag-not-ddr]]、[[vca1-jumper-short-fake-death]]。
