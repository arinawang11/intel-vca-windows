---
name: vca1-spad5-is-gold-flag-not-ddr
description: "SPAD[5] 在 0.4 协议下是恢复标志位（GOLD_IMAGE 等），不是 DDR 大小；\"1 MB\" 是误读"
metadata:
  node_type: memory
  type: project
  originSessionId: 175cf619-7b92-4a9e-9f2f-a1626de497b4
  modified: 2026-11-15T19:07:14.248Z
---

驱动注释 `plx_lbp.c:355` 写 "read card memory size"，把 `SPAD[5]` (DATA_LOW) 当 DDR MB 数。**协议 0.4 起这个寄存器变成标志位**（`plx_lbp_ifc.h:263-267`）：

```c
#define PLX_GOLD_IMAGE                  (0x01)
#define PLX_PROCESSOR_TERM_TRIP_STATUS  (0x02)
#define PLX_POWER_BUTTON_OVERRIDE_STATUS (0x04)
```

`plx_lbp_get_rcvy_state()` (plx_lbp.c:1142-1181) 读的就是它：bit0 置位 → `VCA_RCVY_JUMPER_OPEN`。

**两个陷阱：**
1. `vca_lbphand` 打印 "node DDR size = 1 MB (0x00000001)"，实际是 **GOLD 镜像/恢复跳线被拉高**，不是内存 1 MB。协议 < 0.4 时这解读才成立。
2. 握手第 4 步会往 `SPAD[5]` 写 CPUID，所以**握手后再读必然变成 0x1（CPUID 1）或 0**，恢复标志被覆盖。要读恢复标志必须在握手**之前**读，或按驱动那样只在 UP/READY 时读一次。

VCA1 实测：握手前 `SPAD[5]=0x00002000`（无标志位，正常 USER 路径），握手后被写成 CPUID。

**Why:** 把 0x1 读成 "DDR 1 MB" 会得出"内存训练没完成/内存坏"的错误结论，而实际上固件已经在正常响应。

**How to apply:** 看 `SPAD[5]` 先确认协议版本；≥0.4 时按标志位解释，并注意它与 CPUID 复用同一寄存器。参见 [[vca1-lbp-handshake-slot-id]]。
