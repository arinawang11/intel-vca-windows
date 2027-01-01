---
name: vca2-no-card-ssd
description: VCA2 卡上没有 SSD，只有 16MB SPI flash；OS 由宿主 leverage boot 装进 RAMDisk
metadata:
  node_type: memory
  type: project
  originSessionId: 320b5b35-cc81-452c-b0a5-b2b58fe5b7f9
  modified: 2026-11-12T23:31:36.158Z
---

VCA2（Valley Vista）没有板载 SSD：`spec/refs/vca2-hardware-user-guide.txt` 第 23 页只列出「每 CPU 16 MB SPI flash」，第 24 页说明「Intel VCA 2 boots the operating system from the host using … leverage boot. The utility loads the operating system into a RAMDisk that the CPUs boot from」。实测一致：宿主 PCI 只看到 8086:2952（PLX 交换）与 2956（节点端点），没有卡的 SATA/NVMe 控制器；guest 里 `/proc` 只有 `vcablk0`，没有任何 `sd*`/`nvme*`。

**Why:** 因此「利用卡上安装的 SSD 为 node 所用」在这块硬件上不成立；节点根盘本来就是宿主文件经 blockio 服务提供的。`vca_imgpush` 的字符串（`ramdisk phys`、`image spans more windows than the two A-LUT blocks`）也说明它推的是卡侧 RAMDisk，不是闪存/SSD。

**How to apply:** 要做「给节点更多本地存储」，正确路径是**在宿主侧扩展 blockio 后端**，把一个额外镜像/宿主卷作为第二块 vcablk 设备给节点。已实测通过（2026-11-13）：`vca_blkboot5.exe ... --disk2 <img>` 在 OS 阶段页 dev 1 上走 CREATE/RUN，guest 出现 `/dev/vcablk1`；三节点全部验证过「guest 自动挂载 + 写入 16 MiB」——宿主 trace 均为 232 个请求 / 32768 扇区，与 `marker.bin` 的 extent（block 38912–43007 ×8 = LBA 311296–344064）严格吻合（node0 的镜像 apportion 到 43008–47103）。写盘镜像先要 `e2fsck -fy` 回放日志再注入自启单元（见 [[vca2-debugfs-journal-replay]]），读回时同样要先回放日志，否则 debugfs 看到的是未 checkpoint 的旧目录。注意 `VCABLK_MAX_DEVICES=8`，且等待 ack 时必须继续服务已启用的盘，见 [[vca2-vcablk-adddisk-blocking]]。

**OS 支持现状：** 项目已有 Windows KMDF 驱动 `<repo>\driver`（`vcawf.sys`，2026-11-13 构建，已安装并绑定全部 VCA 节点，VcaDevices 类，状态 OK），IOCTL 面覆盖 MAP_BAR / ALLOC_DMA / WAIT_IRQ / RESET_NODE / POWER_BUTTON / READ_SPAD / WRITE_REG / GPIO / ALUT / RID_LUT / DP_READ/WRITE/MAP。多 OS 主线的缺口不是内核驱动框架，而是把 block/net 后端从用户态工具搬进驱动或保持用户态复用这套 IOCTL。见 `spec/00-architecture.md` 的 P1–P6 里程碑。

相关：[[vca2-vop-ko-plt32]]、[[vca2-rid-lut-topology]]
