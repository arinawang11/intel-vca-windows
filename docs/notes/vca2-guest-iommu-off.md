---
name: vca2-guest-iommu-off
description: guest 内核必须 intel_iommu=off，否则 vop 读 guest ring 的 DMA 被 DMAR 拒绝，eth0 永远不出现
metadata:
  node_type: memory
  type: project
  originSessionId: 320b5b35-cc81-452c-b0a5-b2b58fe5b7f9
  modified: 2026-11-13T08:06:25.441Z
---

VCA2 上跑的 Linux guest 必须在 grub 内核命令行加 `intel_iommu=off`（ESP 的 `grub.cfg`，`menuentry` 里那行 `linux`）。

不关 IOMMU 时的症状（2026-11-13 实测）：
- guest 完整启动到 multi-user，块设备零错误，看起来一切正常；
- `dmesg` 每 10 秒刷 `DMAR: [DMA Read NO_PASID] Request device [01:11.0] fault addr 0xffa00000 [fault reason 0x06] PTE Read access is not set`，`[01:00.0]` 写 `0xffa8x000` 同理；
- `vca_virtio_net` 已加载、`vop` 已 probe，但 **NetworkManager 只看到 lo**，netsvc 侧 `peer used_idx 65535`、`status 0x00`。

**Why:** vop/vca 的 out-of-tree 驱动把 guest 的物理地址（`vdev->pa[n]`）直接当 DMA 地址交给硬件，没有经过 `dma_map_*`。IOMMU 开启时这些地址在页表里没有条目，硬件 DMA 被 DRMAR 拒绝；关掉后 DMA 直通物理地址，"恰好"就是驱动假设的语义。

**How to apply:** 关 IOMMU 后同一次启动就能看到 `vca_virtio_net virtio0 eth0: Current addr 02:56:43:41:00:01`、`eth0 ... <BROADCAST,MULTICAST,UP,LOWER_UP>`，netsvc 侧 `peer used_idx` 从 65535 变成 3、`DHCP OFFER 1 ACK 1`。改 `grub.cfg` 需要用 mtools 把 ESP 分区（镜像 offset 2048*512，100MB）dd 出来改完再写回，见 [[vca2-blk-backend-deploy]]。

副作用：`vca_virtio_net` 在 6.8 上会打一条 `netdevice: eth0: Incorrect netdev->dev_addr` WARN（`Current addr` 非零、`Expected addr` 全零），只影响 `dev_addr_lists.c` 的校验，不影响收发包。
