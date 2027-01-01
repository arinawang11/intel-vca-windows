---
name: vca2-power-gpio-function0
description: VCA2 电源/GPIO 寄存器是整卡级(BAR0+0x624)，只能经 DEV_2954 读；经 DEV_2956 读回 0 会让 vca_pulse 安全中止
metadata:
  node_type: memory
  type: project
  originSessionId: 320b5b35-cc81-452c-b0a5-b2b58fe5b7f9
  modified: 2026-11-13T10:18:30.371Z
---

VCA2 的电源按钮位与 CARD_RESET 位在 BAR0+0x624 的整卡级 GPIO 块，节点号只用于选电源位（`PowerBit = {1<<9, 1<<10, 1<<8}`）。该寄存器**只有 function 0（DEV_2954）的驱动实例读得对**；经 node2 的 DEV_2956 读取返回 0，`vca_pulse` 因 CARD_RESET(bit7)=0 判定"GPIO block not initialised"并 ABORT，节点不会被复位（2026-11-13 实测：三轮稳定性测试 node2 全部失败，其余两节点正常）。同理 `vca_goldboot show` 经 DEV_2956 会误报 "boots the GOLD image"。

**Why:** function 2 实例的寄存器窗口不覆盖该卡级块；Intel 参考脚本 [[vca2-no-card-ssd]] 同目录的 `vca_work/tools/boot_mint_node.cmd:74` 也是固定用 `DEV_2954` + 节点号做 power hold/short。

**How to apply:** 任何电源/启动镜像选择操作统一用 `DEV_2954&SUBSYS_10048086` 过滤器 + 节点号；A-LUT/wspad/lbphand status 仍用节点自己的 DEV（2954/2955/2956）。已固化在 `C:\vca_p2\boot_node.ps1` 的 `$powerFilter`。相关：[[vca2-rid-lut-topology]]

宿主蓝屏/重启后整个 GPIO 块会被清成 `0x00000000`（正常 `0x000007ff`），此时 `vca_pulse` 报 `ABORT: CARD_RESET (bit 7) asserted - GPIO block not initialised`。恢复用 `vca_regw.exe DEV_2954 SUBSYS_1004 0x624 0x7ff`（filter 拼成 `DEV_2954&SUBSYS_1004`，只命中 VCA2 的 SUBSYS_10048086，不会打到另一张 SUBSYS_10028086）。注意 `gpio_restore.exe` 在这台机器上不可用：它报 `GET_INFO failed: 122`（ERROR_INSUFFICIENT_BUFFER），因为它编译时的 `VCA_DEV_INFO` 比当前驱动的小，`WdfRequestRetrieveOutputBuffer` 直接拒绝；需要写 GPIO 时用 `vca_regw`，别用 `gpio_restore`。
