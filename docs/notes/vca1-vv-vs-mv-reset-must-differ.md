---
name: vca1-vv-vs-mv-reset-must-differ
description: VV/VCA1 没有电源按钮和 BIOS 恢复选择线，node_up 的 5208ms 脉冲用错了 GPIO 位；VV 只认 24ms 复位脉冲
metadata:
  node_type: memory
  type: project
  originSessionId: 175cf619-7b92-4a9e-9f2f-a1626de497b4
  modified: 2026-11-17T11:03:07.902Z
---

**VCA1（VV/ValleyVista）与 VCA2（MV/MonteVista）的复位和 BIOS 恢复机制在源码层面完全不同，不能共用一套操作。**

| 项 | MV/VCA2 | VV/VCA1 | 证据 |
|---|---|---|---|
| 首次启动 | `plx_init_vca_g2_gpios()` + `kthread_run(plx_first_boot_mgr)`（电源循环线程：5208ms 长按 + 500ms + 208ms 短按） | `plx_card_reset()` → **24 ms 复位脉冲** | `plx_main.c:1118-1127` |
| 电源按钮 bit8/9/10 | 支持 | **不支持**（`plx_hw.c:1203` 静默跳过、`1155` 返回错误） | `plx_hw.c:1199-1207` |
| BIOS 恢复选择 | bit4/5/6 = `BIOS_RCV_MODE_CPU0/2/1` | **无** —— bit4/5/6 是 `SMB ID0/1/2` | `plx_hw.h:100-113`、`spec/01-plx87xx.md` §7.1 |
| `plx_turn_rcv_mode()` | `_clear_bit(plx_bios_rcv_bits[cpu])` | **静默空实现**（两个分支都不进） | `plx_hw.c:1215-1225` |
| 复位位 CPU0/1/2 | bit2 / bit1 / bit3 | **bit1 / bit2 / bit3** | `plx_hw.h:93-98` |

**后果：`node_up.cmd` → `gpio_pulse.ps1` → `vca_pulse.exe` 在 VCA1 上按的是 VV 没有语义的电源键位（bit9/10 长按 5208ms）。** 这不是"VCA1 的复位方式"，是 MV 的复位方式被误用到 VV 上。

**VV 的正确复位接口**：`vca_nodeop <dev> <subsys> reset <node>` → `IOCTL_VCA_RESET_NODE` → `VcawfResetNode()`（`Reset.c:151-191`）→ `VcaResetBitFromNode(NodeIndex, VCA_CARD_VV)` → `VcawfPulseGpio(bit, VCA_RESET_PULSE_MS=24)` + `VCA_RESET_SETTLE_MS=100` + 2000 ms 去抖。

**但 VV 原生复位对已死的 node0 也无效（2026-11-17 实测）**：exit=0，90 s 内 i7_READY 恒为 0、链路恒为 gen1 x0。说明故障在复位线之外。

**GOLD 镜像恢复对 VCA1 不可用（2026-11-17 更正真因）**：`vca_goldboot.exe gold` 报 `GPIO_LINE failed: 1`。旧结论说是「`IOCTL_VCA_GPIO_LINE` 是 0.11 才加的、本机 0.10」，**错了**——实测本机驱动是 `0.14.0.0`（2026-11-15）。真因是驱动**有意禁用**：`Ioctl.c:542` 对 `IOCTL_VCA_GPIO_LINE` 要求 `CardType == VCA_CARD_MV`，VV 直接返回 `STATUS_NOT_SUPPORTED`。同处 `Ioctl.c:440` 的 `IOCTL_VCA_POWER_BUTTON` 也一样只放行 MV。三个 GPIO 类 IOCTL 里**只有 `IOCTL_VCA_RESET_NODE` 接受 VV**（`Ioctl.c:431`）。

**★ 唯一还开着的可控脉冲信道：`IOCTL_VCA_WRITE_REG`（`Public.h:92`）= `vca_regw.exe`。** 它是 debug-only 逃逸口（`Ioctl.c:1141-1173`，在 `#endif` 之前），**没有任何 card_type 门禁**，只要 offset 4 字节对齐且落在 BAR0 内就直写。`vca_pulse.exe` 正是靠它绕过 POWER_BUTTON 的门禁（`vca_pulse.c:12-15` 注释明说）。但它写的是 **MV 的 `1<<9/10/8`**；在 VV 上必须改成 **`1<<1/2/3`**，且时长可用 `argv[3]`/`argv[4]` 任意指定——这是驱动硬编码 `VCA_RESET_PULSE_MS=24` 之外**唯一能改脉冲宽度的手段**，尚未实测。

**工具调用陷阱**：`vca_nodeop` 必须传**三个独立参数**：
```
vca_nodeop DEV_2954 SUBSYS_1002 reset 0
```
传预拼接的 `"DEV_2954&SUBSYS_1002"` 会让它拼成 `DEV_2954&SUBSYS_1002&reset` → `no device matching`。它自己会拼 `&`（`vca_nodeop.c:187-197`）。

相关：[[vca1-node0-proven-dead]]、[[vca1-gpio-writable-all-bits]]、[[vca1-spad5-is-gold-flag-not-ddr]]
