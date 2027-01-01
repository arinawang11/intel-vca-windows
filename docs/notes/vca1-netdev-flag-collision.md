---
name: vca1-netdev-flag-collision
description: "vca_lbphand status 会把 NET_DEV_UP(bit10) 误显示为 \"UP\"，导致 node_up.cmd 的 UP 检测假阳性"
metadata:
  node_type: memory
  type: project
  originSessionId: 175cf619-7b92-4a9e-9f2f-a1626de497b4
  modified: 2026-11-15T19:08:59.726Z
---

两个 `UP` 常量位不同，但在同一寄存器里：

- `PLX_LBP_i7_UP` = **bit 0** = `0x00000001` —— 固件刚启动、等主机握手（`plx_lbp_ifc.h:40`）
- `PLX_LBP_i7_NET_DEV_UP` = **bit 10** = `0x00000400` —— 节点 OS 里 virtio-net 网卡已经 up（`plx_lbp_ifc.h:51`）

`vca_lbphand.exe` 的 `I7Flags()` 两个都打印成字符串 `" UP "`（`vca_lbphand.c:180` 和 `:188`）。而 `node_up.cmd:146` 用

```cmd
vca_lbphand.exe %DEV% %VCA_SUBSYS% status | findstr /c:" UP " >nul
```

判断节点是否已启动。**一个已经走到 OS 阶段、网卡已 up 的节点，输出里同样含 " UP "**，于是 UP 检测通过，但那是 NET_DEV_UP 而不是 i7_UP。

**Why:** 这个假阳性通常不是问题（两个方向都能继续），但它会让"节点没起来"和"节点已到 OS 阶段"看起来一样；反过来，一个 `i7_READY` 但网卡没起的节点可能被误判。排障时若看到 "UP" 而节点明显没走完流程，先看原始 `SPAD[2]` 数值而不是字符串。

**How to apply:** 判 UP 要用 `SPAD[2] & 0x1`，判 OS 阶段要用 `SPAD[2] & 0x2000`（`PLX_LBP_i7_DRV_PROBE_DONE`，node_up.cmd:250 就是这么做的），判网卡用 `& 0x400`。不要依赖 `status` 的字符串。同见 [[vca1-lbp-handshake-slot-id]]。
