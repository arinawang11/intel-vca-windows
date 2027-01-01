---
name: vca2-nmi-bugcheck-80
description: 宿主反复蓝屏 0x80/0x4F4454/0x30 是平台侧不可归因 NMI，CPER 无 BDF，不是 VCA 卡报错
metadata:
  node_type: memory
  type: project
  originSessionId: 175cf619-7b92-4a9e-9f2f-a1626de497b4
  modified: 2026-11-14T19:32:26.209Z
---

宿主在 VCA2 调试期间反复蓝屏，签名逐字节相同：

```
BUGCHECK_CODE 0x80 (NMI_HARDWARE_FAILURE)
Arg1 0x4F4454 ('TDO')   Arg2 0x30 (status byte)
MODULE_NAME memory_corruption / MEMORY_CORRUPTION_LARGE
栈 KiIdleLoop -> PoIdle -> PpmIdleGuestExecute -> KiNmiInterrupt -> HalHandleNMI
```

已观测：2026-11-14 20:48、22:21、11-15 02:07、02:55。

WHEA CPER 记录（476 B，2 段）解出来是 Processor Generic：`errType=0`（internal/
unclassified）、`processorId=0x43`、`targetAddr/requestorId/responderId/instrIP` 全 0，
**没有 PCI Express 段**。错误若来自 VCA 节点或 PLX 交换机，CPER 必然带 BDF，因此这是
宿主平台侧在 MMIO/BAR2 压力下的 NMI，与具体哪个节点好坏无关 —— 不能据此判卡。

`whea_decode.ps1` 的原先偏移是错的，正确布局：Section Count 在 `+0x08`（不是 `0x0A`）、
记录长度在 `+0x12`、描述符的 Section Type GUID 在 `+0x10`（不是 `+0x0C`）。按错误偏移
解码会把 Processor Generic 误显成「vendor specific」，掩盖上面这个结论。

排除法实测：单独 `vca_regw 0x624 0x7ff`、单次 `vca_pulse`、两次并行 `vca_pulse` 都不崩。

相关：[[vca2-hypervisor-iommu-active]]
