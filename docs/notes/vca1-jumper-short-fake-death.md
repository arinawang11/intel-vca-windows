---
name: vca1-jumper-short-fake-death
description: "VCA1 node0/node1 长期\"固件从未运行\"是跳线碰撞短接造成的假象，分离后三节点全活"
metadata:
  node_type: memory
  type: project
  originSessionId: 175cf619-7b92-4a9e-9f2f-a1626de497b4
  modified: 2026-11-15T19:07:07.739Z
---

VCA1 的 node0/node1 曾长期被判为"固件从未执行"（peer config header `command=0x0000`、`BAR0=0`，而 node2 正常）。真正原因是**卡上有一根因碰撞而短接的跳线**，2026-11-16 分离后三节点立刻全部恢复。

分离后的实测（同一次会话、同一套工具）：
- 三节点 peer cfg `command=0x00100144`、`BAR0=0xA7900000`、`SPAD[2]=0x04000001`（v0.4 UP）
- MAC 连续真实：`aa:bb:cc:dd:ee:xx/57/58`
- 分离前所有"reset 24ms/3s/8s/10s/20s + 电源轨拉低"全失败，分离后一次成功——**说明那些复位手段从头到尾都不是瓶颈**

**Why:** 在那之前我花了大量时间用复位时长、电源轨、E5 握手去拯救一个硬件被短接的节点，两次把 PEX 寄存器读数误判为故障证据（`reg_base+0x78=0x00010000`、`0x160=0x00020000` 都是跨代/跨型号的正常差异）。

**How to apply:** VCA1/VCA2 出现"某个节点独立不启动、同卡其它节点正常"时，**先问物理跳线和机箱状态，再动寄存器**。判断依据只用 peer config header（`reg_base+0x1000+0x04/0x10`），不要用 SPAD[2]（驱动会写 `i7_DOWN` 进去）。参见 [[vca2-rid-lut-topology]]、[[vca1-lbp-handshake-slot-id]]。
