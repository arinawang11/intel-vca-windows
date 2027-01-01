# 00 · 总体架构（micro-VFIO）

## 1. 设计原则

内核驱动只做「资源中介」，所有协议逻辑放用户态。

| | 传统内核驱动 | micro-VFIO |
|---|---|---|
| 内核代码量 | ~15k 行 | ~1.5–2k 行 |
| 蓝屏面 | 大 | 极小 |
| 迭代速度 | 改一次 = 重启 | 改一次 = 重跑进程 |
| Linux 代码复用 | 需重写 | 30–40% 逐函数搬运 |
| 代价 | 无 | doorbell 走 IOCTL，吞吐受限 |

MVP 阶段吞吐不是指标，先打通。

## 2. 分层

```
┌────────────────────────────────────────────────────┐
│ GUI：VCA Manager (WPF)                             │
│   三节点状态 / 启动 / 停止 / 内嵌 RDP               │
├────────────────────────────────────────────────────┤
│ 用户态：vcaengine.exe                              │
│   PLX 初始化、A-LUT/RID LUT                        │
│   LBP 启动、SPAD、门铃                             │
│   virtio-net 后端 → Wintun / TAP                   │
│   vcablk 后端 → 镜像文件（自研块协议，非 virtio-blk）│
├────────────────────────────────────────────────────┤
│ 内核：vcawf.sys (KMDF)                             │
│   BAR 映射并共享给用户态                           │
│   WdfCommonBuffer（物理连续 DMA 环）               │
│   INTx 转发为用户态事件                            │
│   GPIO 复位 / 电源按钮                             │
│   WdfChildList 子设备                              │
├────────────────────────────────────────────────────┤
│ 硬件：PLX 8749 + NTB + 3× node endpoint            │
└────────────────────────────────────────────────────┘
```

## 3. 内核驱动职责（vcawf.sys）

必须做：
- 绑定卡上全部 PCI 功能：`10B5:8749`、`8086:2952`（DMA，独立功能）、`2954-56`
  节点端点、`10B5:8717`、`2952`（PEX DMA）、`2958-5A` 节点上游口；兼容
  Intel 品牌化 ID `2953/2954-5A` 与 PLX `87A0/A1/B0/B1/87D0/87E0`
- 交换端口从 **config space `0xC8C`** 读 `link_side`(bit31)/`port_id`(bit0)，
  算出 `reg_base = 0x3E000 - port_id*0x2000 + link_side*0x1000`
- DMA enabler 必须建在 **`0x2952` DMA 功能**上，不是卡上游口
- GPIO 0x624 只允许经交换端口（card/switch/node-upstream）访问；节点端点的
  BAR0 属于 Xeon 自己，DMA 功能只有 8K，两者都不能碰这个偏移
- `WdfDeviceMapIoSpace` / `MmMapIoSpaceEx` 映射 BAR0，`PAGE_NOCACHE`
- 把 BAR 映射到用户进程（`IoAllocateMdl` + `MmBuildMdlForNonPagedPool` + `MmMapLockedPagesSpecifyCache(UserMode)`）
- `WdfCommonBufferCreate` 分配物理连续 DMA 内存，同时导出内核 VA + 逻辑地址 + 用户 VA
- `WdfInterruptCreate` 注册 INTx，ISR 里只记录状态并 `WdfInterruptQueueWorkItemForIsr`，由 work item 置事件
- 子设备：`WdfChildList` 为三个节点创建 PDO（先只做标识，不绑定功能驱动）
- 电源/复位：GPIO 写时序（PASSIVE_LEVEL）

不做：
- LBP 协议解析
- virtio 队列处理
- 地址翻译算法（用户态做，寄存器由用户态直接写）

## 4. IOCTL ABI（草案）

设备接口 GUID 待定；`FILE_DEVICE_UNKNOWN`，`METHOD_BUFFERED`。

| IOCTL | 功能 | 输入 | 输出 |
|---|---|---|---|
| `IOCTL_VCA_GET_INFO` | 卡数量、BDF、BAR 物理地址/长度 | 无 | `VCA_CARD_INFO[]` |
| `IOCTL_VCA_MAP_BAR` | 把指定 BAR 映射到调用进程 | `{card, bar}` | `{user_va, length}` |
| `IOCTL_VCA_ALLOC_DMA` | 分配 common buffer | `{size, align}` | `{user_va, kernel_va, phys, size, handle}` |
| `IOCTL_VCA_FREE_DMA` | 释放 | `{handle}` | 无 |
| `IOCTL_VCA_WAIT_IRQ` | 阻塞等待中断（带超时） | `{timeout_ms}` | `{count, status}` |
| `IOCTL_VCA_RESET_NODE` | GPIO 复位脉冲 | `{node}` | 无 |
| `IOCTL_VCA_POWER_BUTTON` | 短按/长按 | `{node, hold_ms}` | 无 |
| `IOCTL_VCA_READ_SPAD` | 读 PLX SPAD（调试用） | `{offset, width}` | `{value}` |
| `IOCTL_VCA_WRITE_REG` | 原始寄存器写（仅 Debug 构建） | `{bar, offset, width, value}` | 无 |

安全：`FILE_DEVICE_SECURE_OPEN` + 管理员 ACL；`IOCTL_VCA_WRITE_REG` 只在 Debug 构建暴露。

## 5. 内存与中断模型

### 5.1 BAR

- 内核映射一次，缓存虚拟地址。
- 用户态映射由驱动按需创建；进程退出时驱动在 `EvtFileCleanup` 里 `MmUnmapLockedPages`。
- 所有 MMIO 访问用 `READ_REGISTER_*` / `WRITE_REGISTER_*` 语义（用户态映射无法用这两个宏，需在用户态用 `volatile` + `_ReadWriteBarrier`，并在驱动文档里标注风险）。

> 待验证：用户态直接 MMIO 在 x64 上可行，但需要 `PAGE_NOCACHE` 且不能假设写合并顺序；关键门铃写后加 `MemoryBarrier()`。

### 5.2 DMA

- 描述符环必须物理连续 → `WdfCommonBufferCreate`。
- 驱动同时返回：内核 VA、逻辑地址（给 PLX DMA 引擎）、用户 VA（给 vcaengine 填描述符）。
- 一致性：`WdfCommonBufferGetAlignedLogicalAddress` 得到的地址在开启 IOMMU 时是 IOMMU 视角地址；本项目开发期关闭 VT-d，逻辑地址 = 物理地址。
- **DMA 是独立 PCI 功能 `8086:2952`**（BAR0 8K，通道基址 `0x200`），enabler 必须建在它上面，不能建在卡上游口。
- 环规格：2048 × 16 B 描述符、64 B 对齐；48 bit 地址拆进 `dw1/dw2/dw3`；完成判定看硬件回写的 `dw0[31]` VALID 位，不依赖中断（`plx_dma.h:33-50`、`plx_dma.c:508-541`）。
- DMA 的 RID LUT 要用实际 bus/device 算 `(bus<<8)|(dev<<3)|1`，写到 `reg_base+0xDB8`（`plx_hw.c:155-197`）。

### 5.3 中断

- **只有共享 INTx**：`plx_intr.c:498-502` 用 `goto intx` 无条件跳过 MSI。
- ISR：读 `DBIC`（`reg_base + IntrRegBase + 0xC50`，主机侧 `IntrRegBase=0`，链路侧 `0x10`），读回 0 必须返回 `FALSE`；有本设备的位才 ack、计数、`KeSetEvent`。
- 16 个门铃：门铃 0 固定给 LBP，1–15 动态分配。
- 用户态 `IOCTL_VCA_WAIT_IRQ` 等待事件，超时返回；LBP 侧超时值必须按用户态实际下发值（握手 30 s、命令 1 s），不能照抄内核 1 s/100 ms 默认值。

### 5.4 VOP 传输层（详见 `03-virtio-vop.md`）

| 对象 | 规格 | 位置 |
|---|---|---|
| 设备页 DP | 4 KiB，magic `0xC0011DEA`，version `0x6`；槽从 184 B 起、步长 208 B，card/host 各一份视图 | 宿主 DRAM，PA 写 SPAD0/1 |
| vring | 每队列 1024 项，4 KiB 对齐，每侧 32 KiB；**对端永不访问** | 各侧本地 |
| kvec ring | 3 个尺寸类 + used 环，86,016 B | 各侧本地，对端经 BAR 孔径访问 |
| net 队列 | 固定 2 条（RX=0 / TX=1），legacy 布局，仅协商 `OFFSET_RXBUF(24)` 与 `DMA_MAP(30)` | — |
| 跨侧写 | 载荷首字节写 0–127 的 offset，DMA 目的 64 B 对齐；接收缓冲需比帧长多 191 B | — |
| 门铃节流 | 最小间隔 2 ms，收到后 4 ms 窗口 | — |

`sizeof(struct vca_bootparam)` 源码未硬编码，按字段对齐复算为 184 B；Windows 侧必须用同一规则
复算并做运行时校验，否则 DP 槽位全部错位。

### 5.5 显示与控制台

**VOP 不是显示协议**：`vop_main.c:1015` 写的是 "Virtio Over PCIe"，源码树内没有 framebuffer、
分辨率字段或 virtio-console 实现（`vcassd` 里 `virtio_console_fd` 恒为 -1，无读写线程）。
官方 GUI 路径是节点侧自己解决：

- 节点 Linux 用 KVM/Xen 起 guest，把 Iris Pro `00:02.0` 直通（`--host-device pci_0000_00_02_0`，
  `pci=['00:02.0']`）；
- 画面走 QEMU `-vnc`，RDP 由 iptables 做端口转发；
- VNC/RDP 流量仍然经过 virtio-net，因此 P6 依赖 P5。

证据：`apps_src/kvm_scripts/kvmsetup.sh:453-457,539`、`apps_src/xen_scripts/windows_card_gfx_vm.hvm`。

所以「三个 Windows 桌面」= 三个节点各跑一个 GPU 直通 guest + 三条 VNC 链路，
不需要任何显示虚拟化驱动，也不需要改 VOP。

## 6. 里程碑

| 节点 | 内容 | 人日 | 验收 |
|---|---|---|---|
| P1 | 枚举 + BAR 映射 + 原始读写 | 3 | 读回 PLX 寄存器，值稳定 |
| P2 | KMDF 加载 + GPIO 复位/上电 | 10 | 节点风扇转，状态位变化 |
| P3 | LBP 启动（RAMDISK 路径） | 25 | 节点控制台出字（串口/SSH） |
| P4 | vcablk 块后端 | 20 | 节点从镜像盘启动，`dd` 校验 |
| P5 | virtio-net | 30 | 节点拿 IP，宿主 ping 通 |
| P6 | 三节点 + GPU 直通 + VNC | 20 | 三个 Windows/Linux 桌面 |

块后端必须早于 net：官方 `LBP_BOOT_BLKDISK` 启动盘就是 vcablk 设备，没有它节点只能走
RAMDISK，重启即丢。

## 7. 风险

1. **VT-d / DMA alias**：Windows 无 `pci_add_dma_alias`。开发期关 VT-d/KDP；若必须开，需评估 `DEVPKEY_Device_DmaRemappingPolicy`。
1.1 **A-LUT 初始化顺序缺陷**：Linux 在 `plx_alm_init()`（`plx_main.c:496`）之前就调用了
    `_plx_a_lut_enable()`（`plx_hw.c:483`），此时 `segments_num=0`，清表循环实际不清任何
    硬件表项。Windows 侧必须改成"先 ALM 初始化，再显式清表，最后使能"。
1.2 **双侧宏同时打开**：`plx_hw.h:54-55` 同时定义了 `VCA_ALUT_CARD_SIDE` 与
    `VCA_ALUT_HOST_SIDE`，导致 `a_lut` 与 `a_lut_peer` 同时为真（`plx_hw.c:403-418`）。
    移植时必须按宿主机角色二选一。
1.3 **INTx 共享**：ISR 不能用"有中断就返回 TRUE"的写法，DBIC 读到 0 必须放行给其它设备。
2. **BAR 分配**：S2600WF 必须把 `Memory Mapped I/O size` 设为 256 GB。
3. **用户态 MMIO 顺序**：门铃写必须严格有序，出错表现为「节点无响应」而不是蓝屏，难查。
4. **LBP 超时值**：Linux 的 jiffies 超时要换算成 ms，不能照抄。
5. **块后端节奏**：请求环 1024、完成环只有 32；高并发下后端最多阻塞 2 s，前端请求环满等 120 s。
   Windows 实现必须复用同一组深度，不能自行放大完成环（节点侧按 32 编址）。
6. **MTU 不匹配**：节点脚本硬编码 65521，宿主侧 netdev 默认 1500，源码没有自动改宿主 MTU 的代码。
   必须两边一致，否则大包被丢；65 KiB 时节点只有 64 条 BIG 缓冲，超过就 `-ENOSPC`。
7. **Wintun 是 L3**：没有 Ethernet 头，节点 DHCP 广播不通。MVP 用静态 IP + 宿主路由/NAT，
   需要 DHCP/广播时换 TAP（需第三方签名驱动）。
8. **块页地址会变**：节点重启后 `bootparam->blockio_dp` 指向新页，后端必须检测变化后重新
   `ioremap`，否则读写旧页。
9. **CardType 不能传错**：VV（VCA1）与 MV（VCA2）的复位 GPIO 位序不同
   （`plx_hw.c:44-52`，VV=CPU0 bit1/CPU1 bit2，MV=CPU0 bit2/CPU1 bit1）。在本卡上必须传
   `VCA_CARD_MV`，传 0 会按 VCA1 位序复位到错误节点。详见 `05-vca1-assessment.md`。
