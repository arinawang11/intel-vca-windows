---
name: vca2-hypervisor-iommu-active
description: 2026-11-13 起宿主启用 Hyper-V/WSL2，HypervisorPresent 变 True，VCA 的 DMA 开始经过 root hypervisor DMAR
metadata:
  node_type: memory
  type: project
  originSessionId: 175cf619-7b92-4a9e-9f2f-a1626de497b4
  modified: 2026-11-14T07:48:24.436Z
---

2026-11-13 用户启用 WSL2 后，宿主状态从 `HypervisorPresent=False` / `hypervisorlaunchtype Off`
变为 `HypervisorPresent=True` / `hypervisorlaunchtype Auto` / VBS 状态 2（运行中）。

**Why:** 此前排查蓝屏时据此得出"VT-d 不在链路中"，这个结论现在失效。Hyper-V 接管 IOMMU 后，
VCA 卡的 DMA 要经过 root hypervisor 的 DMAR 表。实测节点端点仍可用（BAR0/BAR2 映射正常、
`bus_master 1`、device page 已发布），所以目前没有症状，但任何 DMA 故障都要先怀疑这里。

**How to apply:** 分析 VCA 的 DMA/蓝屏问题时，先确认 `(Get-CimInstance Win32_ComputerSystem).HypervisorPresent`，
不要假设 VT-d 已关闭。WSL2 也是 [[vca2-ntb-network-plan]] 里宿主侧 Linux 网络栈的载体。
