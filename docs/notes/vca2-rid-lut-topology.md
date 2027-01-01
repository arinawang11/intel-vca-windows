---
name: vca2-rid-lut-topology
description: VCA2 主机 BAR2 全 FF 的根因是 PLX RID LUT 硬编码了旧 root port 总线号，必须按当前拓扑重算
metadata:
  node_type: memory
  type: project
  originSessionId: 320b5b35-cc81-452c-b0a5-b2b58fe5b7f9
  modified: 2026-11-12T00:14:00.158Z
---

VCA2 卡的 host→node BAR2 孔径（1GB）在 2026-11-11 18:02 整机意外断电后全 0xFFFFFFFF、写入丢失，节点固件把 device page 判为无效（version_frontend 4294967295, rc -2）并停在 BOOTING_BLOCK_IO。

根因：PLX 交换机的 RID LUT 被 `vca_recovery.cmd` 硬编码为 `0xAE010001`（root port 总线 0xAE）。断电后整机 PCIe 重新枚举，卡挂到了 root port 总线 0x17，旧 LUT 与新拓扑不符 → 所有 BAR2 事务变成 Unsupported Request。A-LUT、BAR 配置镜像、桥窗口、驱动 PFN 映射全都正确，所以从软件侧查不出问题。

正确值（驱动公式，见 `plx_hw.c:plx_rid_lut`）：
`(root_port_bus<<24) | ((root_port_dev&0xf)<<19) | (root_complex_bus<<8) | ((rc_dev&0xf)<<3) | 0x00010001`
本机 rc_bus=0x01、rc_dev=0、root_port_dev=0 → **0x17010101**。
注意 bit16 是使能位：`0x17000001`、`0x17010001` 都无效，只有带 0x00010000 的 `0x17010101` 能恢复孔径。

自校准办法：读寄存器 `0x3EC90`，它由硬件维护、等于 `root_port_bus<<8`，无需依赖 PnP 枚举。

寄存器偏移（按 port 分）：
- port0（DEV_2954/DEV_2956，reg_base 0x3E000）：NT 0x3EDB4 / link 0x3FDB4，DMA 0x3EDB8 / 0x3FDB8
- port1（DEV_2955，reg_base 0x3C000）：NT 0x3CDB4 / 0x3DDB4，DMA 0x3CDB8 / 0x3DDB8
DMA 值 `(grandparent_bus<<8)|1`：node0/node1 = 0x1801，node2 = 0x1D01。

**Why:** 这个值随 PCIe 枚举变化，任何写死总线号的恢复脚本在下次断电/重新枚举后都会再次让整张卡"看起来坏了"。
**How to apply:** 任何恢复/冷启动流程先用 `C:\vca_p2\fix_ridlut.ps1`（从 0x3EC90 推)、或至少手工写 0x17010101 到上述 NT 偏移，再判断 BAR2 是否真的故障。相关：[[intranet-ops]]
