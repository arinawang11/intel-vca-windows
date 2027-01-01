# 03 · virtio 传输层与 virtio-net / blockio / VOP 规格

> 分析对象为 Intel VCA 2（VCASS）Linux 源码。全程只读，未修改任何源文件。
> 结论均给出 `file:line`；结构体大小按源码对齐规则用 MinGW gcc 复算（源码未硬编码），已标注「复算」。

## 0. 约定与结论摘要

| 缩写 | 绝对路径 |
|---|---|
| `M/` | `<repo>\src\modsrc\vca\` |
| `A/` | `<repo>\apps_src\src\` |

| 术语 | 含义 |
|---|---|
| host / card | x86 宿主侧 / VCA 计算卡（节点）侧；`link_side=false` 为 host，`true` 为 card |
| DP | Device Page，宿主 DRAM 中的 4 KiB 共享设备页 |
| vring | 每个 virtqueue 的 desc/avail/used 环，位于本侧本地内存 |
| vqconfig | 共享页中描述「本侧 vring 地址与深度」的条目 |
| kvec ring | 双侧各自分配、供对端写入的「缓冲区描述环」，是跨侧数据通道 |
| doorbell | PLX 门铃寄存器，写本侧 `DBIS` 触发对端中断 |
| VOP | Virtio Over PCIe，`M/vop/vop_main.c:1015` 的模块描述明确写为 "Virtio Over PCIe" |
| LBP | 卡上 BIOS/引导协议，独立于 virtio |
| vcablkfe / vcablk_bckend | 块 I/O 前端（卡）/ 后端（宿主） |

**结论摘要**

1. **VOP 不是显示/控制台协议**，而是 "Virtio Over PCIe" 传输层；本套源码中没有任何 framebuffer、分辨率或 virtio-console 实现（`M/vop/vop_main.c:1015`；全目录检索无 console/fb 命中）。
2. **对端永远不直接访问本侧 vring**。每侧只读自己的 vring，跨侧只通过共享 DP、对端 kvec ring 和门铃交互（`M/vop/vop_main.c:381-493`、`M/vop/vop_kvec_buff.h:207-239`）。
3. virtio-net **固定 2 个队列、每个 1024 项、legacy 布局**；只协商 `OFFSET_RXBUF(24)` 与 `DMA_MAP(30)`；无 MQ/GSO/checksum/CTRL_VQ；10 字节 virtio-net 头被跳过，实际用「载荷首字节写 offset」对齐（`A/vcassd_virtio_backend.h:63-86`、`M/vop/vop_common.c:866-940`）。
4. 块设备**不是 virtio-blk**，是自研 vcablk 协议：共享 8 KiB 设备页 + 1024 项请求环 + 32 项完成环，镜像文件用 `kernel_read/kernel_write/vfs_fsync` 服务；单队列、无多队列（`M/blockio/vcablk_common/vcablk_common.h:40-144`、`M/blockio/vcablk_bcknd/vcablk_bcknd_media.c:119-163`）。
5. Windows 移植**只需替换宿主侧**，节点侧 Linux 的 `vop.ko`、`vca_virtio_net.ko`、`vcablkfe.ko` 保持不变；内核必须提供 DP/连续 DMA 缓冲/BAR 映射/INTx，协议状态机、virtio-net 后端和块镜像服务可全部放用户态（见 §7）。

---

## 1. 共享内存与 vring 布局

### 1.1 物理拓扑

```
┌──────────────────────── host x86 ────────────────────────┐
│ 4 KiB DP（coherent，SPAD0/1 公布 PA）                     │
│ host 本地 vring ×2（各 32 KiB，仅 host 访问）             │
│ host kvec ring（约 84 KiB，card 通过 BAR 孔径写入）       │
│ host RX/TX 缓冲池（card 可 DMA / 可孔径读取）             │
└───────────────┬──────────────────────────────────────────┘
                │ PLX 8749（门铃 + BAR 孔径 + DMA）
┌───────────────┴──────────────────────────────────────────┐
│ card 本地 vring ×2（各 32 KiB，仅 card 访问）             │
│ card kvec ring（约 84 KiB，host 通过 BAR 孔径写入）       │
│ card 块设备页 8 KiB + 请求/完成环（host 通过孔径访问）    │
└──────────────────────────────────────────────────────────┘
```

| 对象 | 所在侧 | 物理位置来源 | 对端如何访问 | 证据 |
|---|---|---|---|---|
| 4 KiB DP | host DRAM | `dma_zalloc_coherent(VCA_DP_SIZE)`，PA 写 SPAD0/1 | card 通过自身 BAR 孔径读 | `M/plx87xx/plx_main.c:118-130`、`M/plx87xx/plx_hw.c:1807-1812` |
| host vring | host 本地 | `__get_free_pages(GFP_DMA32)` + `dma_map_single` | **不访问** | `M/vop/vop_vringh.c:794-861` |
| card vring | card 本地 | `__get_free_pages(GFP_DMA32)` + `dma_map_single` | **不访问** | `M/vop/vop_main.c:409-431` |
| host kvec ring | host DRAM | 同上，PA 写入 card 的 `ctrl` | card 通过孔径写 | `M/vop/vop_kvec_buff.c:240-292`、`M/vop/vop_main.c:733-745` |
| card kvec ring | card DRAM | 同上，PA 写入 host 的 `ctrl` | host 通过孔径写 | `M/vop/vop_vringh.c:863-900` |
| 块设备页/环 | card DRAM | `dma_zalloc_coherent` / `kmalloc GFP_DMA` | host 通过孔径读写 | `M/plx87xx/plx_main.c:741-758`、`M/blockio/vcablk/vcablk.c:63-120` |

### 1.2 Device Page 布局

常量：`VCA_DP_SIZE=4096`、magic `0xC0011DEA`、协议版本 `0x6`（`M/common/vca_dev_common.h:267-272`）。host 初始化时清零并填 magic/version/门铃（`M/plx87xx/plx_boot.c:72-86`）。

DP 内从 `sizeof(struct vca_bootparam)` 开始，按 `vca_total_desc_size()` 步长放置设备槽；每个槽包含 card 视图与 host 视图各一份（`M/vop/vop_vringh.c:255-269`、`M/common/vca_dev_common.h:254-264`）。

| 偏移 | 内容 | 大小（复算） | 说明 |
|---:|---|---:|---|
| 0 | `vca_bootparam` | 184 B | magic/version/门铃/blockio/MAC 等 |
| 184 | slot0 card `vca_device_desc` + config | 64 B | card 驱动读取的「设备」视图 |
| 248 | slot0 card `vca_device_ctrl` | 40 B | card 侧控制/门铃/kvec 地址 |
| 288 | slot0 host `vca_device_desc` + config | 64 B | host 侧驱动读取的镜像视图 |
| 352 | slot0 host `vca_device_ctrl` | 40 B | host 侧控制/门铃/kvec 地址 |
| 392 | slot1 起始 | — | 步长 `vca_total_desc_size` = 208 B |
| … | … | … | DP 内约可放 18 个槽（184 + 18×208 = 3928） |

> 大小说明：`vca_device_desc` 8 B、`vca_vqconfig` 16 B、`vca_device_ctrl` 40 B、`virtio_net_config` 10 B；net 的 aligned desc = 64 B，槽 = 2×(64+40) = 208 B。为按对齐规则复算值，源码未硬编码。

`vca_device_desc` 字段：type/num_vq/feature_len/config_len/status + 柔性 config（`M/common/vca_dev_common.h:42-49`）。`vca_device_ctrl` 字段：vdev、config_change、vdev_reset、guest/host ack、used_address_updated、六个门铃、kvec 地址/元素数（`M/common/vca_dev_common.h:73-88`）。

**bootparam 关键字段**

| 字段 | 偏移（复算） | 用途 | 证据 |
|---|---:|---|---|
| magic/version_host/version_card | 0/4/8 | 协议校验 | `M/common/vca_dev_common.h:120-122` |
| h2c_config_db | 48 | card 侧注册的全局配置门铃号；host 写设备后用它通知 card 扫描 | `M/common/vca_dev_common.h:125`、`M/vop/vop_main.c:959-969` |
| blockio_dp | 144 | 块设备页物理地址 | `M/common/vca_dev_common.h:144` |
| blockio_ftb_db | 152 | 块前端→后端门铃 | `M/common/vca_dev_common.h:145` |
| mac_addr[6] | 156 | LBP 读取的节点 MAC | `M/common/vca_dev_common.h:146` |

### 1.3 vring 布局（legacy，num=1024）

`vring_init()` 把 desc 放在起始地址，avail 紧随 desc，used 按 `align` 向上取整（`M/vca_virtio/uapi/vca_virtio_ring.h:143-149`）；`vring_size()` 公式见同文件 153-158。

| 区域 | 偏移 | 大小 | 内容 |
|---|---:|---:|---|
| desc | 0 | 16384 | 1024 × 16 B：addr/len/flags/next（`M/vca_virtio/uapi/vca_virtio_ring.h:66-74`） |
| avail | 16384 | 2054 | flags(2)+idx(2)+ring[1024](2048)+used_event(2)（77-81、140） |
| padding | 18438 | 2042 | 对齐到 4 KiB |
| used | 20480 | 8198 | flags(2)+idx(2)+used_elem[1024](8192)+avail_event(2)（84-95、141） |
| `_vca_vring_info` | 28678 | 8 | avail_idx + magic（`M/common/vca_dev_common.h:208-211`） |
| padding | 28686 | 4082 | 页对齐 |
| **总计** | | **32768** | 8 页，order-3 |

每侧分配时使用 `PAGE_ALIGN(vring_size(num,4096)+sizeof(_vca_vring_info))`，并以 `GFP_DMA32` 保证可 DMA（`M/vop/vop_main.c:414-424`、`M/vop/vop_vringh.c:811-846`）。`vqconfig.address` 写入整个 vring 的 DMA/物理地址，`vqconfig.num=1024`（`M/vop/vop_main.c:467`、`M/plx87xx/plx_hw_ops_vca_csm.c:52-55`）。

### 1.4 两侧各自看到什么

| 观察项 | host 侧 | card 侧 |
|---|---|---|
| 自己的 vring | 可读写；desc 地址 = `sg_dma_address`（RECV）或 `sg_phys`（SEND） | 同左 |
| 对端 vring | 完全不可见，也没有映射 | 完全不可见 |
| 对端缓冲区 | 通过 kvec ring 中的 `iov_base/iov_len` 获知，再用 BAR 孔径/DMA 访问 | 同左 |
| 对端 feature | 读对端 desc 的第二半（accepted 位图） | 同左 |
| 对端状态 | `status` 字节、`DRIVER_OK` | 同左 |
| 门铃 | 读对端 ctrl 中的 `h2c_*`，写本侧 `DBIS` | 读对端 ctrl 中的 `c2h_*` |

关键点：`vca_device_ctrl` 的注释明确 `c2h_*` 由 host 设置、`h2c_*` 由 guest/card 设置（`M/common/vca_dev_common.h:66-72`）；`_vop_add_device` 与 `vop_setup_irqs` 分别分配并写回这两组门铃（`M/vop/vop_main.c:688-726`、`M/vop/vop_vringh.c:902-951`）。

### 1.5 特性位

| 位 | 名称 | 是否提供 | 行为 | 证据 |
|---:|---|---|---|---|
| 5 | `VIRTIO_NET_F_MAC` | 仅 host 视图 | host 写 host desc 的 feature 与 config；card 视图未提供，节点网卡默认随机 MAC | `M/vop/vop_vringh.c:740-752`、`M/vca_virtio/vca_virtio_net.c:1798-1804` |
| 24 | `VIRTIO_NET_F_OFFSET_RXBUF` | 是 | 接收缓冲首字节携带 offset；传输进入「feature alignment」模式 | `A/vcassd_virtio_backend.h:83-86`、`M/vop/vop_common.c:1267-1271` |
| 28 | `VIRTIO_RING_F_INDIRECT_DESC` | 否 | 传输层允许保留；与 DMA_MAP 同时出现会被强制关闭 | `M/vca_virtio/vca_virtio_ring.c:873-901` |
| 29 | `VIRTIO_RING_F_EVENT_IDX` | 否 | 传输层允许保留，但后端未 advertise | 同上 |
| 30 | `VIRTIO_RING_F_DMA_MAP` | 是 | desc.addr 用 DMA 地址；仅 RECV 队列置位，SEND 队列清除 | `M/vop/vop_main.c:433-444`、`M/vca_virtio/vca_virtio_ring.c:281-306` |
| 32 | `VIRTIO_F_VERSION_1` | 否 | `feature_len=4` 不可能提供；走 legacy 布局 | `A/vcassd_virtio_backend.h:64`、`M/vca_virtio/vca_virtio.c:227-235` |

`vca_vring_transport_features()` 逐位保留 INDIRECT/EVENT_IDX/VERSION_1/DMA_MAP，其余清掉（`M/vca_virtio/vca_virtio_ring.c:873-901`）。`vq->dma_map` 在建队时由 feature 决定（同文件 847）。

### 1.6 kvec ring：跨侧唯一数据通道

两侧各分配 **一个** `vop_kvec_buff`，其中含 3 个可用环 + 1 个 used 环：

| 结构 | 内容 | 证据 |
|---|---|---|
| `vop_peer_kvec` | `struct kvec iov; u16 head; u8 flags;`，8 B 对齐，24 B | `M/vop/vop_kvec_buff.h:115-119` |
| `vop_peer_used_kiov` | `u32 len; u16 head;`，8 B 对齐，8 B | `M/vop/vop_kvec_buff.h:125-130` |
| header | `idx[3]`、`used_idx`、`send_max_size[3]`、取消字段、`buff[]` | `M/vop/vop_kvec_buff.h:160-170` |
| 环数量 | 3 个（小/巨/大），按观测到的 `send_max_size` 选择 | `M/vop/vop_kvec_buff.h:38`、`M/vop/vop_kvec_buff.c:69-116` |

容量公式与实例：

```
PAGE_ALIGN(sizeof(header) + 3*num*sizeof(peer_kvec) + num*sizeof(used_kiov))
= PAGE_ALIGN(32 + 3*1024*24 + 1024*8)
= PAGE_ALIGN(81952) = 86016 B
```

（`M/vop/vop_kvec_buff.c:210-215`；`num_write_descriptors` 取 RECV 队列深度 1024，`M/vop/vop_main.c:658-663`、`M/vop/vop_vringh.c:863-900`。）

工作方式：

1. 发送方从本侧 SEND vring 取 desc，解析出对端接收缓冲的 `iov_base/iov_len`。
2. 发送方把数据写入对端 kvec ring 指定槽位（DMA 或 memcpy），并把 `idx` 前推。
3. 通过 `c2h/h2c_vdev_avail_db`（或 `used_db`）发 heads-up 门铃；门铃受 2 ms 最小间隔、4 ms 窗口节流（`M/vop/vop_kvec_buff.c:60-63`、`M/vop/vop_main.c:331-352`）。
4. 接收方的 `vsd` 线程轮询 used 环，调用 `vca_vringh_complete_kern()` 完成本侧 vring（`M/vop/vop_kvec_buff.c:582-620`）。

### 1.7 DMA 对齐与地址限制

| 约束 | 数值 | 用途 | 证据 |
|---|---:|---|---|
| PLX DMA 目的地址对齐 | 64 B | `new_dst = ALIGN(dst,64)` | `M/vop/vop_common.c:56`、`M/vop/vop_common.c:787-795` |
| offset 上限 | 127 | 首字节 offset 只能 0–127 | `M/vop/vop_common.c:57`、`M/vop/vop_common.c:818` |
| 发送额外空间 | 191 B | `SEND_ALIGN_OVERHEAD_SIZE = 127+64` | `M/vop/vop_common.c:62` |
| 中间 DMA 缓冲 | 64 KiB | 无 alignment feature 时使用 | `M/bus/vop_bus.h:43`、`M/vop/vop_common.c:500-560` |
| 低地址告警 | < 16 MiB | `CHECK_DMA_ZONE` | `M/common/vca_common.h:375`、`M/vop/vop_main.c:429` |

因此接收缓冲区必须比帧长多至少 191 B；net 的 `MAX_PACKET_LEN` 系列都加了 256 B（`M/vca_virtio/vca_virtio_net.c:50-52`）。

### 1.8 单设备内存预算（host 侧，Windows 规划用）

| 区域 | 数量/大小 | 是否 card 可见 | 说明 |
|---|---|---|---|
| DP | 4 KiB | 是 | PA 写 SPAD0/1 |
| host vring | 2 × 32 KiB | 否 | 仅 host 引擎访问 |
| host kvec ring | 86,016 B | 是 | card 写入描述符 |
| host RX 缓冲 | 最大约 6.0 MiB（6.28 MB） | 是（DMA 目标） | 64×65,810 + 170×9,274 + 278×1,774（见 §3.2） |
| host TX 缓冲 | 按队列占用 | 是（孔径读取） | 建议池化，避免每包分配 |
| 块请求环 | 32,792 B | 是 | card 分配，host 映射 |
| 块完成环 | 280 B | 是 | 同上 |
| 块暂存池 | 15 × 4 KiB | 否 | host 后端内部 |

块环大小由 `sizeof(vcablk_ring)` 24 B + 元素数 × 元素大小算出（复算；`M/blockio/vcablk_common/vcablk_common.h:73-84`、`M/blockio/vcablk/vcablk.c:128-142`）。

---

## 2. 模块归属与生产者/消费者

### 2.1 构建产物

| 模块 | 源文件 | 归属侧 | 角色 | 证据 |
|---|---|---|---|---|
| `vca_virtio.ko` | `vca_virtio/vca_virtio.c` | 双侧 | virtio 总线/设备核心，导出注册 API | `M/vca_virtio/Kbuild:6`、`M/vca_virtio/vca_virtio.c:212-263`、`318-370` |
| `vca_virtio_ring.ko` | `vca_virtio/vca_virtio_ring.c` | 双侧 | 本地 vring 实现（add/kick/get_buf/DMA map） | `M/vca_virtio/Kbuild:6`、`M/vca_virtio/vca_virtio_ring.c:281-306` |
| `vca_vringh.ko` | `vca_virtio/vca_vringh.c` | 双侧 | 本地 vringh 访问（desc 迭代/完成） | `M/vca_virtio/Kbuild:6`、`M/vca_virtio/vca_vringh.c:882-906` |
| `vca_virtio_net.ko` | `vca_virtio/vca_virtio_net.c` | 双侧 | virtio-net 驱动；host 侧是「后端网卡」，card 侧是「前端网卡」 | `M/vca_virtio/vca_virtio_net.c:1721-1922` |
| `vop.ko` | `vop/*.c` | 双侧 | VOP 传输层；card 侧 probe 时注册，host 侧 CSM_START 时注册 | `M/vop/Kbuild:6-12`、`M/plx87xx/plx_main.c:354-358`、`M/plx87xx/plx_hw_ops_vca_csm.c:52-55` |
| `vcablkfe.ko` | `blockio/vcablk/*` | **仅 card** | 块前端：产生请求、消费完成、暴露 `/dev/vcablkX` | `M/blockio/Kbuild:7-8`、`M/plx87xx/plx_main.c:360-366` |
| `vcablk_bckend.ko` | `blockio/vcablk_bcknd/*` | **仅 host** | 块后端：消费请求、读写镜像、产生完成、提供 misc ioctl | `M/blockio/Kbuild:7-9`、`M/plx87xx/plx_main.c:345-350` |
| `plx87xx.ko` | `plx87xx/*` | 双侧 | 枚举 PLX、DP/SPAD/门铃/DMA/BAR；按 `link_side` 注册不同子设备 | `M/plx87xx/plx_main.c:317-372` |
| `vca_csm.ko` / `vca_mgr*.ko` | `vca_csm/`、`vca_mgr/` | 仅 host | 卡状态管理与节点管理 | `M/plx87xx/plx_main.c:321-343` |
| `vca_device/` | 仅 `vca_device.h` | 无模块 | 老内核兼容头，不是设备实现 | `M/vca_device/vca_device.h:1-40` |

### 2.2 注册点与侧别

| 事件 | 侧 | 调用 | 结果 | 证据 |
|---|---|---|---|---|
| PLX probe，host | host | `plx_register_device()` 注册 `vca_csm`、`vca_mgr`、`vcablkebe_register()` | `/dev/vcaXY`、块后端 misc | `M/plx87xx/plx_main.c:317-352` |
| PLX probe，card | card | `vop_register_device(..., dnode=0)`、`vca_csa`、`vcablk_register()` | card 侧 VOP + 块前端 | `M/plx87xx/plx_main.c:353-366` |
| `CSM_START` | host | `plx_start()` → `vop_register_device(..., dnode=id+1)` | `/dev/vop_virtioXY` | `M/plx87xx/plx_hw_ops_vca_csm.c:44-55`、`M/vop/vop_vringh.c:1274-1304` |

> host 侧 VOP **不在 PLX probe 时创建**；它要等用户态 `CSM_START`（`A/vcactrl.cpp:2258-2266`）。这一点决定了 net 设备的可用时序（见 §6）。

### 2.3 数据流：谁生产、谁消费

| 数据流 | 生产者 | 中间通道 | 消费者 |
|---|---|---|---|
| card 发出帧（card TX） | card `vca_virtio_net` 的 `start_xmit`，写 card SEND vring | card vrd → `transfer_write` → host kvec ring → host RX vring | host `vca_virtio_net` 的 `receive_*` |
| host 发出帧（host TX） | host `vca_virtio_net` 的 `start_xmit`，写 host SEND vring | host vrd → `transfer_write` → card kvec ring → card RX vring | card `vca_virtio_net` 的 `receive_*` |
| 块读 | card `vcablkfe` 产生 `REQUEST_READ` | card 请求环（host 映射） | host `vcablk_bckend`，读镜像文件后写 card 缓冲 |
| 块写 | card `vcablkfe` 产生 `REQUEST_WRITE` | 同上 | host 后端先从 card 缓冲取数据，再写镜像文件 |
| 块完成 | host 后端写完成环 + `done_db` | card 完成环 | card `vcablk_disk_ack_irq` → `__blk_end_request_all` |
| 控制/状态 | card 写 `status`/`used_address_updated` | `c2h_vdev_conf_db` | host VOP bh |
| 热插拔 | host 写 DP 槽 + `h2c_config_db` | 全局配置门铃 | card `vop_extint_handler` → scan |

### 2.4 一个容易误解的点

host 侧也运行 `vca_virtio_net.ko`，并且它创建的是**一张真实的 host netdev**；card 侧同样创建一张 netdev。二者不是「服务端/客户端」的用户态进程，而是同一套 virtio-net 驱动在两侧各跑一份，方向由「谁的 SEND 环」决定（`M/vca_virtio/vca_virtio_net.c:883-930`、`M/vop/vop_main.c:244-299`）。因此 Windows 侧要实现的是 **host 侧这套驱动的等价物**，不是改节点驱动。

---

## 3. virtio-net

### 3.1 队列数与队列深度

| 项目 | 值 | 证据 |
|---|---:|---|
| 设备队列数 | **2**（RX=0，TX=1） | `A/vcassd_virtio_backend.h:63-72`、`M/vop/vop_main.h:91-92` |
| 队列深度 | 1024 | `A/vcassd_virtio_backend.h:67-72`、`M/common/vca_dev_common.h:190` |
| 是否 MQ | 否；`max_queue_pairs` 强制为 1 | `M/vca_virtio/vca_virtio_net.c:1736-1744`、`1855-1856` |
| 是否有 CTRL_VQ | 否 | 同上 1738-1744 |
| find_vqs 允许的最大 nvqs | `< 4` 且 ≤ `num_vq` | `M/vop/vop_main.c:505-512` |
| VOP 对 num_vq 的硬限制 | 必须 **恰好 2** | `M/vop/vop_main.c:663-666` |

### 3.2 缓冲区格式与大小

| 类型 | 负载大小 | 数量上限 | 说明 | 证据 |
|---|---:|---:|---|---|
| NORMAL | 1514+256 = 1774 | 剩余槽位 | 标准 1500 MTU | `M/vca_virtio/vca_virtio_net.c:50`、`531-544` |
| JUMBO | 9018+256 = 9274 | `(1024/2)/3 = 170`（受 `num_packets_jumbo=256` 上限） | 9K | `M/vca_virtio/vca_virtio_net.c:39-40`、`51`、`1876-1878` |
| BIG | 65536+256+18 = 65810 | `(1024/2)/6 = 85`，受 `num_packets_big=64` 上限 | 65K；节点 MTU 65521 时只有 BIG 能收全帧 | `M/vca_virtio/vca_virtio_net.c:42-43`、`52`、`1872-1874` |

> 复算：RX 环 1024 个描述符、每条缓冲链 2 个描述符，因此最多 512 条链。填充顺序是先 BIG（64）→ JUMBO（170）→ NORMAL（278），合计约 6.0 MiB。

| 项 | 值 | 证据 |
|---|---:|---|
| `virtio_net_hdr` 长度 | **10 B**（legacy，无 MRG/VERSION_1） | `M/vca_virtio/vca_virtio_net.c:1831-1835` |
| RX 每条链描述符数 | 2（hdr + payload） | `M/vca_virtio/vca_virtio_net.c:557-565` |
| TX 每包描述符数 | ≥2（hdr + payload，最多 `MAX_SKB_FRAGS+2`） | `M/vca_virtio/vca_virtio_net.c:868-880` |
| RX 填充触发 | 填到 `vq->num_free` 为 0，然后 kick | `M/vca_virtio/vca_virtio_net.c:660-683` |

### 3.3 RX 路径与 offset 机制

RX 队列方向：card 发出 → host 收；或 host 发出 → card 收。接收方的缓冲区由接收方驱动预先挂到自己的 RX vring；发送方通过 kvec 拿到对端缓冲区地址。

| 步骤 | 动作 | 证据 |
|---:|---|---|
| 1 | 接收方 `add_recvbuf_small()` 分配 skb，hdr 放在 skb 控制块，payload 是 skb 线性区 | `M/vca_virtio/vca_virtio_net.c:529-584` |
| 2 | 两条 SG：`hdr_len` + `skb->len`，加入本地 RECV vring；RECV 队列的 desc.addr 是 DMA 地址 | 同上 557-565；`M/vca_virtio/vca_virtio_ring.c:281-306` |
| 3 | 接收方 kick RX 队列 → `vop_notify_peer()` → `vop_kvec_buf_update()` 把接收缓冲的 kvec 写入对端 kvec ring | `M/vop/vop_main.c:274-299`、`M/vop/vop_kvec_buff.c:533-580` |
| 4 | 发送方 `transfer_write()` 只处理第 2 个 kvec（载荷），**跳过第 1 个 10 B 头** | `M/vop/vop_common.c:875-885` |
| 5 | 发送方计算 64 B 对齐目的地址，得到 offset（0–127），在载荷首字节写 offset，再从 offset 处写帧数据 | `M/vop/vop_common.c:787-830`、`M/vop/vop_common.c:739-756` |
| 6 | 接收方 `receive_processed()` 读载荷首字节作为 offset；`receive_small()` 执行 `skb_reserve(offset)` | `M/vca_virtio/vca_virtio_net.c:442-449`、`326-337` |

**协议不变量**

- offset 不能为 0；`iowrite8(offset, payload_start)` 是「先写数据、后写 offset」的顺序（`M/vop/vop_common.c:810-819`）。
- 发送方要求载荷缓冲长度 ≥ `data_size + 191`，否则返回 `-ENOSPC`（`M/vop/vop_common.c:892-906`）。
- 接收方 `receive_small` 只适用于 small 路径；若出现 MRG/大包路径，`vca_virtio_net_features()` 会关闭 OFFSET_RXBUF（`M/vca_virtio/vca_virtio_net.c:1705-1718`）。本后端 GSO=0，所以始终 small + offset。

### 3.4 TX 路径

| 步骤 | 动作 | 证据 |
|---:|---|---|
| 1 | 协议栈调用 `start_xmit()`；`xmit_skb()` 填 10 B 头（GSO/csum 均为 0） | `M/vca_virtio/vca_virtio_net.c:883-930`、`816-881` |
| 2 | SG 通常为 hdr + payload；`vca_virtqueue_add_outbuf()` 加入 SEND vring | 同上 868-880 |
| 3 | `vca_virtqueue_kick()` → `vop_notify_self()` → 唤醒本地 `vrd` 线程；**不写 PCIe 门铃** | `M/vop/vop_main.c:244-267` |
| 4 | `vrd` 从本地 SEND vring 取 desc；SEND 队列 DMA_MAP 已清，desc.addr = `sg_phys` | `M/vca_virtio/vca_virtio_ring.c:281-306`、`M/vop/vop_main.c:433-444` |
| 5 | `transfer_read()` 取第 2 个 kvec 的 `iov_base` 作为物理地址；`transfer_write()` 写入对端接收缓冲 | `M/vop/vop_common.c:629-686`、`866-940` |
| 6 | 发送完成后以 used 环/门铃通知对端；本侧释放 skb | `M/vop/vop_common.c:866-940` |

TX 队列背压：当 `num_free < 2+MAX_SKB_FRAGS` 时停子队列，等 used 回收后再开（`M/vca_virtio/vca_virtio_net.c:908-924`）。

### 3.5 kick / doorbell / 中断注入

| 事件 | 发起方 | 机制 | 接收方 | 证据 |
|---|---|---|---|---|
| 本侧提交 TX | 任一侧 | `vop_notify_self()` → 本地 `descriptor_read_notification()`，**无 PCIe 写** | 本侧 `vrd` 线程 | `M/vop/vop_main.c:244-267` |
| 本侧补充 RX | 任一侧 | `vop_notify_peer()` → 写对端 kvec ring → heads-up 门铃 | 对端 `vsd/vrd` | `M/vop/vop_main.c:274-299`、`331-352` |
| 对端有新 used | 任一侧 | `c2h/h2c_vdev_used_db` | 对端中断处理 | 同上 |
| 对端有新 avail | 任一侧 | `c2h/h2c_vdev_avail_db` | 对端中断处理 | 同上 |
| status 变化 / reset | card | `c2h_vdev_conf_db` | host conf IRQ → bh | `M/vop/vop_main.c:183-222` |
| used 地址更新 | card | `c2h_vdev_conf_db` | host bh → `vop_virtio_init_post` | `M/vop/vop_main.c:522-535`、`M/vop/vop_vringh.c:113-127` |
| 新设备出现 | host | `bootparam->h2c_config_db` | card `vop_extint_handler` → hotplug work | `M/vop/vop_vringh.c:1020-1026`、`M/vop/vop_main.c:917-929` |
| 节点网络状态 | card | 写 SPAD `i7_READY`，不是门铃 | host 侧查询 | `M/plx87xx/plx_hw_ops_vop.c:95-101` |

中断注入细节：

- **只使用共享 INTx，MSI 被显式禁用**：`plx_setup_interrupts()` 注释 "Disable MSI for now..." 并 `goto intx`（`M/plx87xx/plx_intr.c:493-512`）。
- 门铃在 ISR 中按注册的 callback 解复用；ISR 必须正确 ack，否则共享线会被占死（同文件；`M/plx87xx/plx_hw_ops_vop.c:32-77`）。
- heads-up 节流：最小发送间隔 2 ms，收到后维持 4 ms 窗口（`M/vop/vop_kvec_buff.c:60-63`）；等 avail 的超时 500 ms（同文件 57-58）。

### 3.6 MAC / IP / 宿主桥接

| 项目 | 现状 | 证据 |
|---|---|---|
| host 侧 netdev MAC | `FE:00:00:00:<card_id+1>:<cpu_id+1>`；`mac[3]` 从未赋值（保持 host desc config 初值 0），`mac[5]` 被赋值两次，`H_MAC_3`(0) 被覆盖 | `M/vop/vop_vringh.c:740-752`、`M/common/vca_dev_common.h:275-279` |
| card 侧 netdev MAC | card 视图未提供 `VIRTIO_NET_F_MAC`，`virtio_net` 走 `eth_hw_addr_random()` | `M/vca_virtio/vca_virtio_net.c:1798-1804`、`A/vcassd_virtio_backend.h:83-86` |
| 节点最终 MAC | 由 `vcactrl` 从 LBP `GET_MAC_ADDR` 读取后，在节点脚本里 `ip link set eth0 address ...` 覆盖 | `A/vcactrl.cpp:883-891`、`1703`、`1722` |
| 节点 IP | 配置为静态地址或 DHCP；静态时 `ip addr add` + `route add default`，DHCP 时 `dhclient eth0` | `A/vcactrl.cpp:1698-1730` |
| 节点 MTU | 硬编码 `65521` | `A/vca_defs.h:85`、`A/vcactrl.cpp:1702/1720` |
| host IP | 取配置 `host_ip`；若节点是 DHCP，则用配置的 `bridge-interface` 名或默认路由接口查 host 地址 | `A/vcactrl.cpp:1493-1550` |
| 宿主桥接 | **源码不创建 bridge、不打开 TAP、不把 host netdev 加入 bridge**；`bridge-interface` 只用于查 IP | 全 `A/` 检索仅见配置解析与 `get_hostip`；`A/vcassd_common.h:74` 的 `tap_fd` 从未使用 |
| 实际部署方式 | 需由外部脚本/网络管理器预先创建 bridge 并 attach host netdev；节点侧 eth0 与 host netdev 是同一 L2 域的两端 | 「未确认」外部脚本细节，不在本源码树 |

> 注意：host netdev 默认 MTU 1500，而节点脚本设置 65521；现有实现要求 host 侧同样设置 65521（或统一改小），否则大包会被丢弃/分片。源码中没有自动设置 host MTU 的代码（`A/` 检索无 host 侧 mtu 命令）。

### 3.7 限制与异常

| 限制/异常 | 说明 | 证据 |
|---|---|---|
| 单队列 | 无 MQ，`netif_set_real_num_tx/rx_queues(dev,1)`；多核收发包会争用同一环 | `M/vca_virtio/vca_virtio_net.c:1855-1856` |
| 无 checksum/GSO offload | 后端 GSO=0，feature 只提供 24/30；协议栈走软件路径 | `A/vcassd_virtio_backend.h:42`、`83-86` |
| BIG 缓冲仅 64 条 | MTU 65521 时只有 BIG 能容纳整帧；超过 64 个在途大帧会 `-ENOSPC` | `M/vca_virtio/vca_virtio_net.c:42-43`、`1872-1874`、`M/vop/vop_common.c:892-906` |
| header 不传输 | `transfer_write` 跳过 iov[0]，对端 10 B 头保持 0（本用法可接受） | `M/vop/vop_common.c:875-885` |
| offset 为 0 非法 | 接收方会打印错误，但仍继续 | `M/vca_virtio/vca_virtio_net.c:442-447` |
| `mac[3]` 未设置、`mac[5]` 重复赋值 | host MAC 第 4 字节依赖 host desc config 的初值；Windows 复刻时必须显式写 `mac[3]=0`，并按 card/cpu 填 `mac[4]/mac[5]` | `M/vop/vop_vringh.c:745-752` |

---

## 4. 块 I/O（vcablk，不是 virtio-blk）

### 4.1 协议性质

| 项目 | 结论 | 证据 |
|---|---|---|
| 是否 virtio-blk | **否**；没有 `VIRTIO_ID_BLOCK`，没有 virtio vring | `M/blockio/vcablk_common/vcablk_common.h:1-144`、`M/blockio/Kbuild` |
| 传输基础 | 共享 8 KiB 设备页 + 两个环形队列 + PLX 门铃 | `M/plx87xx/plx_main.c:741-758`、`M/blockio/vcablk/vcablk.c:405-509` |
| 扇区 | 512 B | `M/blockio/vcablk_common/vcablk_common.h:31-32` |
| 磁盘数 | host 后端最多 8（`vcablk_bcknd_max_dev`） | `M/blockio/vcablk_bcknd/vcablk_bcknd.c:47-49` |
| 多队列 | **否**；每盘一个 legacy `blk_init_queue` | `M/blockio/vcablk/vcablk_disk.c:943` |
| 请求环深度 | 1024 | `M/blockio/vcablk/vcablk_disk.h:48-52` |
| 完成环深度 | 32 | 同上 |
| 设备页大小 | 2 × PAGE_SIZE = 8 KiB | `M/plx87xx/plx_main.c:47` |

### 4.2 设备页与握手

设备页结构（`M/blockio/vcablk_common/vcablk_common.h:121-144`）：

| 字段 | 作用 |
|---|---|
| `version_frontend` | 前端版本，必须 = `0x04` |
| `dev_page_size` | 页大小 |
| `reinit_dev_page` | 前端每次初始化置 1，后端打开后置 0 |
| `name[256]` | 前端 OS/内核版本 |
| `valid_magic_bcknd` | 后端写 `0xB10CBACE` |
| `num_devices` | 设备数 |
| `destroy_devpage` | 销毁握手（INIT=1/END=2） |
| `notify_backend_db` | 前端→后端门铃 |
| `notify_frontend_db` | 后端→前端门铃 |
| `devs[]` | 每盘 `vcablk_device_ctrl` |

`vcablk_device_ctrl` / `vcablk_device_response` 字段见 `M/blockio/vcablk_common/vcablk_common.h:86-112`。

**握手时序**

1. card 侧分配 8 KiB coherent 页，填 version=0x04、size、`reinit_dev_page=1`、name、门铃号（`M/blockio/vcablk/vcablk.c:405-493`）。
2. card 把页的 DMA 地址写入 `bootparam->blockio_dp`，并 ring `blockio_ftb_db`（`M/plx87xx/plx_hw_ops_blockio.c:126-142`）。
3. LBP 块启动阶段由固件把页地址写 SPAD DATA_HIGH/LOW；host 读取后写回 bootparam 并 ring 后端（`M/plx87xx/plx_lbp.c:666-681`、`683-741`）。
4. host 后端 `ftb_work` 检测 `blockio_dp` 变化，close 旧页、ioremap 新页，校验 version/size/reinit/destroy/num_devices（`M/blockio/vcablk_bcknd/vcablk_bcknd.c:283-336`、`644-732`）。
5. 校验通过后写 `notify_backend_db`、清 `reinit_dev_page`、写 magic，并把处于 CREATE 状态的盘重新挂到新页（同文件 706-730）。
6. 每盘命令通过 `command` 下发：`CMD_CREATE` → 前端建环/盘；`CMD_RUN` → `add_disk`；`CMD_STOP_*`/`CMD_DESTROY`（`M/blockio/vcablk/vcablk.c:300-336`）。

### 4.3 请求 / 完成格式

| 结构 | 字段 | 大小（复算） | 说明 |
|---|---|---:|---|
| `vcablk_request` | `phys_buff`, `sector`, `sectors_num`, `cookie`, `request_type` | 32 B | 8 B 对齐；`phys_buff` 是节点缓冲的 DMA/物理地址 |
| `vcablk_completion` | `cookie`, `ret` | 8 B | 8 B 对齐 |
| `vcablk_ring` | `num_elems`, `elem_size`, `last_add`, `last_used`, `size_alloc`, `dma_addr`, `elems[]` | 24 B + 元素 | 环形计数器为自由运行 16 位 |
| `request_type` | 1=READ，2=WRITE，3=SYNC | — | `M/blockio/vcablk_common/vcablk_common.h:35-37` |

定义见 `M/blockio/vcablk_common/vcablk_common.h:40-57`、`73-84`。

### 4.4 前端（card）路径

| 步骤 | 动作 | 证据 |
|---:|---|---|
| 1 | `vcablk_disk_request_fn()` 接收 legacy block request | `M/blockio/vcablk/vcablk_disk.c:569-592` |
| 2 | 取一个 `bio_context`（cookie）；若 flush/FUA/sync，先插入一条 `REQUEST_SYNC` | `M/blockio/vcablk/vcablk_disk.c:425-472` |
| 3 | 遍历 bvec，每段 `dma_map_page()` 得 `phys_buff`，填 sector/sectors_num | `M/blockio/vcablk/vcablk_disk.c:311-378` |
| 4 | 每 32 个 bvec 切分一次，先启动上一段；只有最后一段绑定 `req` | `M/blockio/vcablk/vcablk_disk.c:475-511` |
| 5 | 若 sync 在尾部，再插一条 `REQUEST_SYNC` | 同上 501-507 |
| 6 | `vcablk_disk_request_start()` 推进 `last_add`，ring `request_db` | `M/blockio/vcablk/vcablk_disk.c:274-293` |
| 7 | 请求环满时最多等 120 s；每 32 个 bvec 重新取上下文 | `M/blockio/vcablk/vcablk_disk.c:69`、`237-269` |
| 8 | 完成后由 `vcablk_disk_request_done()` 按 cookie 找上下文，保留 `split_request_error`，调用 `__blk_end_request_all()` | `M/blockio/vcablk/vcablk_disk.c:202-229`、`191-199` |

### 4.5 后端（host）路径

| 步骤 | 动作 | 证据 |
|---:|---|---|
| 1 | 请求门铃 IRQ → `vcablk_bcknd_disk_request_irq()` → 请求线程 | `M/blockio/vcablk_bcknd/vcablk_bcknd_disk.c:824-865` |
| 2 | `get_next_request()` 从 ioremap 的请求环拷出同 cookie 的连续段，最多 258 段 | `M/blockio/vcablk_bcknd/vcablk_bcknd_disk.c:735-778`、`66-73` |
| 3 | `request_get_info()` 校验 cookie 一致、类型一致、sector 连续；首/尾允许 SYNC | `M/blockio/vcablk_bcknd/vcablk_bcknd_disk.c:555-647` |
| 4 | sync_before：调用 `media_sync()`；若 size==1 直接回完成 | `M/blockio/vcablk_bcknd/vcablk_bcknd_disk.c:682-690` |
| 5 | 每段 `ioremap` 节点缓冲；按 4 KiB 页切成多次传输；读请求先读镜像到暂存页 | `M/blockio/vcablk_bcknd/vcablk_bcknd_disk.c:441-528`、`177-220` |
| 6 | 传输：无 DMA 通道用 `memcpy_fromio/toio`；有通道用异步 PLX DMA，回调完成 | `M/blockio/vcablk_bcknd/vcablk_bcknd_disk.c:376-439` |
| 7 | 最后一段带 `response_cookie`；回调里写完成后按需 `media_sync()`，再 `send_response()`（ring `done_db`） | `M/blockio/vcablk_bcknd/vcablk_bcknd_disk.c:268-295`、`222-266` |

### 4.6 镜像文件读写

| 操作 | 实现 | 证据 |
|---|---|---|
| 打开 | `filp_open(path, flags|O_LARGEFILE)` | `M/blockio/vcablk_bcknd/vcablk_bcknd_media.c:32-42` |
| 读 | `kernel_read()`（≥4.14.20），否则 `vfs_read()` | `M/blockio/vcablk_bcknd/vcablk_bcknd_media.c:50-69` |
| 写 | `kernel_write()` / `vfs_write()` | 同上 71-90 |
| flush | `vfs_fsync(file, 0)` | 同上 86-90、159-163 |
| 偏移 | `sector << 9` | 同上 119-124 |
| 越界 | `offset+nbytes > size_bytes` → `-EIO` | 同上 126-129 |
| 只读 | 写 → `-EACCES` | 同上 131-134 |
| 短读写 | 只打印 warning，**仍返回 0** | 同上 140-146 |
| 内存盘 | `vmalloc(size)`，sync 空实现 | 同上 95-114、210-229 |

### 4.7 flush 语义

| 层 | 行为 | 证据 |
|---|---|---|
| 前端 | `REQ_OP_FLUSH/REQ_SYNC/REQ_PREFLUSH/REQ_FUA` → `do_sync=true` | `M/blockio/vcablk/vcablk_disk.c:450-458` |
| 前端 | 数据前插 SYNC，数据后插 SYNC | `M/blockio/vcablk/vcablk_disk.c:466-472`、`501-507` |
| 后端 | 首个 SYNC → `media_sync()`；末个 SYNC → 最后传输 `do_flush=true`，完成回调先 `media_sync()` 再回完成 | `M/blockio/vcablk_bcknd/vcablk_bcknd_disk.c:682-690`、`693-715`、`287-290` |
| 文件后端 | `vfs_fsync(file,0)` | `M/blockio/vcablk_bcknd/vcablk_bcknd_media.c:159-163` |
| 内存后端 | no-op | 同上 151-156 |
| 已知不足 | 源码 TODO："consider proper flush, not just sync"；异步 DMA 下 sync_before 仅 `WARN_ONCE` | `M/blockio/vcablk_bcknd/vcablk_bcknd_disk.c:287`、`682-685` |

### 4.8 错误处理与超时

| 场景 | 行为 | 证据 |
|---|---|---|
| 完成环满 | 最多等 2 s（200×10 ms），超时 `-EIO` | `M/blockio/vcablk_bcknd/vcablk_bcknd_disk.c:222-266` |
| 请求 cookie/类型/sector 不连续 | 记录错误并给本次请求回错误完成 | `M/blockio/vcablk_bcknd/vcablk_bcknd_disk.c:555-647` |
| ioremap 节点缓冲失败 | 10 次 × 3 s 重试，失败 `-EIO` | `M/blockio/vcablk_bcknd/vcablk_bcknd_disk.c:359-374`、`66-73` |
| 暂存池耗尽 | 30 s 超时 → `-ENOMEM` | 同上 66-73、`441-470` |
| DMA 提交失败 | `-ENOMEM`，走错误完成 | 同上 `376-439` |
| 前端请求环满 | 最多等 120 s | `M/blockio/vcablk/vcablk_disk.c:69`、`237-269` |
| 前端完成错误 | `split_request_error` 传给最终 request | `M/blockio/vcablk/vcablk_disk.c:202-229` |
| 后端关闭设备页 | 最多等 5 s | `M/blockio/vcablk_bcknd/vcablk_bcknd.c:46` |
| 前端销毁页握手 | 5 s | `M/blockio/vcablk/vcablk.c:61`、`387-403` |

### 4.9 异常与注意

| 异常 | 影响 | 证据 |
|---|---|---|
| SYNC 请求的 `sector/sectors_num/phys_buff` 未初始化 | 后端在 SYNC 时不读这些字段，但会把未初始化数据暴露到共享环；属信息泄漏/健壮性缺陷 | `M/blockio/vcablk/vcablk_disk.c:357-378` |
| 短读写返回成功 | 镜像文件短读/短写被静默接受，可能读到陈旧数据 | `M/blockio/vcablk_bcknd/vcablk_bcknd_media.c:140-146` |
| 完成环仅 32 项 | 高并发下后端最多阻塞 2 s | `M/blockio/vcablk/vcablk_disk.h:52` |
| 请求环 1024 项 | 前端最多等 120 s | `M/blockio/vcablk/vcablk_disk.h:51` |
| 前端声明的 `num_devices` 可达 100+ | host 后端强制截到 8；前端数组按自身页大小分配 | `M/blockio/vcablk/vcablk.c:464-472`、`M/blockio/vcablk_bcknd/vcablk_bcknd.c:706-713` |

### 4.10 用户态控制面

| 动作 | 实现 | 证据 |
|---|---|---|
| 读最大盘数 | `/sys/module/vcablk_bckend/parameters/vcablk_bcknd_max_dev` | `A/vca_blockio_ctl.cpp:36` |
| 校验镜像大小 | ≥512 且为 512 的倍数 | `A/vca_blockio_ctl.cpp:143-163` |
| 打开镜像 | `VCA_BLK_OPEN_DISC`，type=FILE/MEMORY，mode=RO/RW，size | `A/vca_blockio_ctl.cpp:165-197`、`M/blockio/vcablk_bcknd/vcablk_bcknd.c:556-588` |
| 关闭镜像 | `VCA_BLK_CLOSE_DISC`；启动盘 0 的 `EBUSY` 被容忍并提示 | `A/vca_blockio_ctl.cpp:203-222` |
| 启动前打开 | `open_enabled_blk_devs()` 在 LBP 启动前遍历配置打开所有启用的盘 | `A/vcactrl.cpp:2038-2087` |
| 启动盘选择 | 无 LBP 镜像 → `LBP_BOOT_BLKDISK`；有 → `LBP_BOOT_RAMDISK` | `A/vcactrl.cpp:2250-2266` |

---

## 5. VOP 与控制台/显示

### 5.1 名称澄清

| 事实 | 证据 |
|---|---|
| VOP = **Virtio Over PCIe**，不是 video/VOP 显示 | `M/vop/vop_main.c:1015`（`MODULE_DESCRIPTION("Intel(R) Virtio Over PCIe (VOP) driver")`） |
| VOP 提供 virtio 设备发现、配置、门铃、vring/kvec 传输 | `M/vop/vop_main.c:648-775`、`381-566` |
| VOP 设备类型由 `vca_device_desc.type` 决定；net 是 `VIRTIO_ID_NET` | `M/vop/vop_main.c:648-680`、`A/vcassd_virtio_backend.h:61-66` |

### 5.2 是否存在控制台/显示协议

| 项目 | 结论 | 证据 |
|---|---|---|
| 控制台实现 | **无** | `M/vop/` 全目录检索 console/framebuffer/fb_info/resolution/display 均无命中 |
| virtio-console 设备 | 用户态未创建；`vcassd` 只创建 net | `A/vcassd.c:164-184`、`A/vcassd_virtio_backend.c:26-48` |
| 控制台数据结构 | `vca_console_info` 存在，但 `virtio_console_fd=-1`，无打开/读写线程 | `A/vcassd_common.h:65-69`、`A/vcassd.c:410-414` |
| 帧缓冲位置 | **不存在** | 无 fb 相关代码；DP 仅 4 KiB 控制页，vring 是描述符环 |
| 分辨率协议 | **不存在** | 无 mode/resolution 字段或 ioctl |
| 显示驱动关系 | **未确认**；节点 OS 的显示输出不经过 VOP，推测为 BMC/VGA 或独立显卡，源码树未覆盖 | 本源码树无证据 |

### 5.3 协议上是否「可扩展」控制台

`VCA_VIRTIO_ADD_DEVICE` 只校验 `num_vq/config_len/feature_len/desc size`，并不限制 `type`；`_vop_add_device` 只要求 `num_vq==2`（`M/vop/vop_vringh.c:1198-1245`、`M/vop/vop_main.c:663-666`）。因此理论上可以注册一个 type=console 的 2 队列设备，复用 VOP 的 kvec/DMA 通道。但：

- 没有 `vca_virtio_console` 驱动；
- 没有 host 侧 console 后端；
- `vcassd` 没有 console 的 ADD_DEVICE/收包/发包循环；
- 2 队列的 console 语义（RX/TX）与该传输层的 SEND/RECV 约定需要另定。

所以「可扩展」只是传输层不禁止，**不是现有能力**。

### 5.4 若 Windows 侧需要节点控制台

最小可行做法不是改 VOP，而是：
1. 节点继续用 Linux 的串口/虚拟终端或 SSH；
2. Windows 通过 Wintun/TAP + SSH 访问；
3. 若必须复用 VCA 前面板/BIOS 控制台，需另做 LBP/BMC 通道，属本规格范围外（「未确认」）。

---

## 6. 初始化顺序与依赖

### 6.1 时间线

| 时刻 | 侧 | 动作 | 依赖/结果 | 证据 |
|---:|---|---|---|---|
| T0 | host | PLX probe：分配 4 KiB DP、填 bootparam、分配 `blockio_ftb_db`、注册 `vca_csm`/`vca_mgr`/块后端 | `/dev/vcaXY`、块后端 misc 就绪；host VOP 尚未创建 | `M/plx87xx/plx_main.c:965-970`、`118-130`、`317-352`、`1018-1036` |
| T1 | host user | `vcactrl` 在启动前按配置 `VCA_BLK_OPEN_DISC` 打开镜像 | 后端创建 disk，状态 CREATE，等待前端设备页 | `A/vcactrl.cpp:2038-2087`、`A/vca_blockio_ctl.cpp:165-197`、`M/blockio/vcablk_bcknd/vcablk_bcknd.c:230-280` |
| T2 | host user + card FW | LBP 握手/对时；无 LBP 镜像时 `LBP_BOOT_BLKDISK` | 卡固件创建块设备页，PA 写 SPAD DATA_HIGH/LOW | `A/vcactrl.cpp:2244-2266`、`M/plx87xx/plx_lbp.c:666-681`、`683-741` |
| T3 | host | `plx_lbp_blkio_set_devpage()` 把页地址写入 `bootparam->blockio_dp`，ring `blockio_ftb_db` | host 后端开始服务启动盘 | `M/plx87xx/plx_lbp.c:666-681` |
| T4 | host 后端 | `ftb_work` 打开页；`CMD_CREATE` 握手后启动请求/完成环与线程，再发 `CMD_RUN` | 卡固件可读启动盘 | `M/blockio/vcablk_bcknd/vcablk_bcknd.c:283-433` |
| T5 | card | EFI/OS loader 完成；`start_csm()` → `CSM_START` → `plx_start()` 注册 host VOP（dnode=id+1） | `/dev/vop_virtioXY` 出现；使能中断、写 DP 地址 | `A/vcactrl.cpp:2258-2266`、`M/plx87xx/plx_hw_ops_vca_csm.c:44-72`、`M/vop/vop_vringh.c:1274-1304` |
| T6 | card kernel | 启动 Linux，加载 `vop.ko`（dnode=0）：扫描空 DP、注册全局配置门铃、把门铃号写入 `bootparam->h2c_config_db` | host 后续可通知 card 热插拔 | `M/vop/vop_main.c:950-970` |
| T7 | card kernel | 加载 `vcablkfe.ko`：分配 8 KiB 页，version=0x04、reinit=1、name、`notify_frontend_db`，`set_dev_page` 写 bootparam 并 ring 后端 | 后端检测 DP 变化，关旧页/开新页、重挂盘、握手 | `M/blockio/vcablk/vcablk.c:405-509`、`M/plx87xx/plx_hw_ops_blockio.c:126-142`、`M/blockio/vcablk_bcknd/vcablk_bcknd.c:283-336`、`644-756` |
| T8 | card | 块盘 `CMD_CREATE`→建环/建盘，`CMD_RUN`→`add_disk`；节点出现 `/dev/vcablkX` | 块 I/O 可用 | `M/blockio/vcablk/vcablk.c:300-336`、`M/blockio/vcablk/vcablk_disk.c:830-1045` |
| T9 | host user | `vcassd` 等 `VCA_NET_DEV_DOWN`，打开 `/dev/vop_virtioXY`，`VCA_VIRTIO_ADD_DEVICE` | host 分配 host vring/kvec/IRQ，写 DP 槽，ring 全局配置门铃 | `A/vcassd.c:164-184`、`M/vop/vop_vringh.c:1198-1245`、`952-1026` |
| T10 | card | `vop_extint_handler` → hotplug work → `_vop_add_device`：校验 2 队列、分配 3 个 h2c 门铃/IRQ、初始化 kvec、注册 virtio net | card 侧 virtio_net probe 开始 | `M/vop/vop_main.c:917-929`、`648-768` |
| T11 | card | `virtnet_probe` → `find_vqs`：分配 card vring、写 vqconfig、置 `used_address_updated=1`、ring `c2h_vdev_conf_db`、等 host 清零 | host 收到后注册 host virtio device | `M/vca_virtio/vca_virtio_net.c:1721-1922`、`M/vop/vop_main.c:495-566` |
| T12 | host | `vop_virtio_init_post` → 重置 host vringh、注册 host virtio_net、映射 card kvec、kick 本地读 | host netdev 出现 | `M/vop/vop_vringh.c:113-127`、`1340-1370`、`716-770` |
| T13 | both | 双方 `DRIVER_OK` 后 `common_dev_start()` 的 init task 启动 `vrd`/`vdm`/`vsd`；net 数据面可用 | 节点脚本配置 eth0 | `M/vop/vop_common.c:1072-1101`、`1287-1336`、`1341-1380`、`M/vop/vop_main.c:556-557` |

### 6.2 依赖关系

| 依赖 | 说明 | 证据 |
|---|---|---|
| 块后端 → LBP 块启动 | 块启动前必须已有后端和已打开镜像 | T1/T2；`A/vcactrl.cpp:2038-2087` |
| host VOP → CSM_START | host VOP misc 设备在 EFI loader 完成后才创建 | T5；`M/plx87xx/plx_hw_ops_vca_csm.c:44-55` |
| card VOP → 内核启动 | card VOP 在 Linux probe 时注册，早于任何 virtio 设备 | T6；`M/plx87xx/plx_main.c:354-358` |
| net 设备 → vcassd + ADD_DEVICE | 没有 ADD_DEVICE 就没有 DP 槽，card 不会 probe net | T9/T10；`A/vcassd_virtio_backend.c:26-48` |
| host netdev → card find_vqs | host 只在 card 置 `used_address_updated` 后才注册 host virtio device | T11/T12；`M/vop/vop_vringh.c:113-127` |
| 数据面 → 双方 DRIVER_OK | `sync_descr_wait_for_ready()` 同时等本侧和 peer 的 `DRIVER_OK` | T13；`M/vop/vop_common.c:1072-1101` |

### 6.3 与 LBP 的先后关系

| 阶段 | virtio 是否可用 | 说明 |
|---|---|---|
| LBP 握手/对时 | 否 | 仅 SPAD/门铃 |
| LBP 块启动 | 块协议可用；virtio-net/VOP 不可用 | 块后端在 PLX probe 时已注册，早于 CSM_START |
| EFI loader 完成、CSM_START | host VOP 设备节点可用 | 但 net 设备要等节点 Linux + vcassd |
| 节点 Linux + vcablkfe | 块前端接管块页，virtio 块可用 | 后端检测 DP 变化并重挂 |
| 节点 vop + vcassd ADD_DEVICE | virtio-net 设备创建/使能 | 数据面最终在双方 DRIVER_OK 后 |

### 6.4 关键超时

| 超时 | 值 | 证据 |
|---|---:|---|
| VOP reset 等 host_ack | 10 s（100×100 ms） | `M/vop/vop_main.c:199-222` |
| find_vqs 等 used_address_updated 清零 | 10 s（100×100 ms） | `M/vop/vop_main.c:522-535` |
| 后端 ioremap 重试 | 10 × 3 s | `M/blockio/vcablk_bcknd/vcablk_bcknd_disk.c:66-73` |
| 后端完成环空间 | 2 s | `M/blockio/vcablk_bcknd/vcablk_bcknd_disk.c:222-266` |
| 前端请求环空间 | 120 s | `M/blockio/vcablk/vcablk_disk.c:69` |
| 块设备关闭 | 5 s | `M/blockio/vcablk_bcknd/vcablk_bcknd.c:46` |
| VOP 发送/异步 DMA | 3 s / 2 s | `M/vop/vop_common.c:49-52` |
| heads-up 最小间隔/窗口 | 2 ms / 4 ms | `M/vop/vop_kvec_buff.c:60-63` |
| 等 avail heads-up | 500 ms | `M/vop/vop_kvec_buff.c:57-58` |

---

## 7. Windows 最小可行路径

### 7.1 范围

| 侧 | 是否替换 | 说明 |
|---|---|---|
| 节点 card | **不替换** | 继续运行 Linux 的 `vop.ko`、`vca_virtio_net.ko`、`vcablkfe.ko`；它们的对端协议必须被 Windows 精确复刻 |
| 宿主 host | **替换** | Linux 的 `plx87xx` host 部分、host `vop.ko`、host `vca_virtio_net.ko`、`vcablk_bckend.ko`、`vcassd`/`vcactrl` 控制面 |
| 节点 OS | 不改 | 节点仍是 Linux；Windows 只做宿主 |

### 7.2 内核态 / 用户态切分

| 职责 | 必须在内核？ | 原因 | 建议 |
|---|---|---|---|
| 绑定 PLX 交换端口/端点，读 `link_side`、A-LUT/RID LUT | **是** | PCI 配置空间、DMA alias、复位/GPIO | vcawf.sys（KMDF） |
| 映射 BAR0/APER，映射到用户态 | **是** | `MmMapIoSpaceEx` + MDL | 用户态拿到 BAR/APER 指针 |
| 分配 4 KiB DP（物理连续）并写 SPAD0/1 | **是** | 必须是设备可见物理地址 | `WdfCommonBufferCreate`，导出 VA/PA |
| 分配 host kvec ring（86,016 B） | **是** | 物理连续、card 可写 | common buffer，导出 VA/PA |
| 分配 host RX/TX 缓冲池 | **是**（建议） | card 需要 DMA 地址或孔径物理地址 | common buffer 池；用户态 memcpy 进出 |
| 共享内存映射到用户态 | **是** | 用户态需要直接读写 DP/vring/kvec | `MmMapLockedPagesSpecifyCache(UserMode)`，`PAGE_NOCACHE` |
| 注册 INTx，转发为用户态事件 | **是** | 共享 INTx，ISR 需读 DBIC/ack | `WdfInterruptCreate` + 事件/IOCTL |
| 门铃写入 | 否（可用用户态 MMIO） | BAR 已映射；需严格顺序 | 用户态 `volatile` + `MemoryBarrier()`；或 IOCTL 代写 |
| DP/vring/kvec 协议状态机 | 否 | 纯内存协议 | vcaengine.exe |
| virtio-net 后端（RX/TX、offset、heads-up） | 否 | 纯协议 + 内存拷贝 | vcaengine.exe |
| 接入 Windows 网络栈 | **取决方案** | Wintun/TAP/NDIS | 方案 A：Wintun/TAP；方案 B：NDIS |
| 块后端（镜像文件读写、flush） | 否 | 用户态文件 I/O 足够 | vcaengine.exe；可选内核加速 |
| 块设备暴露给 Windows | **不需要** | 后端只是「服务节点请求」，不是本机磁盘 | 不要创建 Windows 块设备 |
| LBP/SPAD/启动控制 | 否 | 寄存器/门铃已映射 | 用户态 |
| PLX DMA 引擎编程 | 可选内核 | DMA 描述符环 + 通道寄存器；轮询 VALID 位可不需 IRQ | MVP 可不用；用 BAR memcpy |

> 关键简化：**块后端不需要 Windows 块设备**。节点把 `phys_buff`（节点物理地址）发过来，host 通过 APER 映射该地址，memcpy 到 4 KiB 暂存页，再读写镜像文件即可（`M/blockio/vcablk_bcknd/vcablk_bcknd_disk.c:376-439`、`441-528`）。这使块后端可以完全用户态。

### 7.3 方案 A：micro-VFIO + 用户态协议引擎（推荐 MVP）

```
GUI / vcaengine.exe
  ├─ LBP/SPAD/启动
  ├─ DP + host vring + kvec ring 协议
  ├─ virtio-net 后端 ── Wintun（L3）或 TAP（L2）
  └─ vcablk 后端 ── 镜像文件 + 4 KiB 暂存
        │  IOCTL（映射/等待中断/分配 common buffer）
vcawf.sys（KMDF）
  ├─ PLX 枚举、BAR/APER 映射
  ├─ DP/kvec/RX/TX common buffer
  ├─ INTx 转发
  └─ 复位/GPIO
```

| 优点 | 代价 |
|---|---|
| 内核代码最少（约 1.5–2k 行），迭代快 | 每包/每请求多一次用户态拷贝（或至少一次） |
| 蓝屏面小；协议错误只崩进程 | 用户态 MMIO 顺序风险；门铃经 IOCTL 时延迟高 |
| 可直接复用 Linux 协议逻辑（逐函数搬运） | 无 L2 桥接（Wintun 是 L3）；DHCP 广播无法直接透传 |
| 块后端无需内核块设备/文件系统驱动 | PLX DMA 不用时吞吐受限；大 MTU 下拷贝成本高 |
| 不需要 NDIS 认证/签名（Wintun 自带签名驱动） | TAP 需第三方签名驱动；Wintun 只支持 IP |

**方案 A 的网络取舍**

| 选项 | 层次 | 能力 | 限制 |
|---|---|---|---|
| Wintun | L3（IP） | 静态 IP、路由、NAT；实现最简单 | 无 Ethernet 头，节点 DHCP 广播不通；需节点静态 IP 或 host 做 DHCP proxy（未确认可行性） |
| TAP-Windows | L2（Ethernet） | 可桥接、可 DHCP、可广播 | 需安装签名 TAP 驱动；仍走用户态读写 |

推荐 MVP：**Wintun + 节点静态 IP + host 路由/NAT**；需要 DHCP/L2 时再切 TAP。

### 7.4 方案 B：内核 virtio 引擎 + NDIS 小端口

```
NDIS 6.x miniport（或移植 NetKVM）
        │  标准 NDIS 发送/接收
内核 virtio-net + VOP 传输（移植 vop/vca_virtio_net）
        │  PLX DMA + 门铃 + 共享页
vcawf.sys（PLX/DP/中断）
```

| 优点 | 代价 |
|---|---|
| 完整 L2 以太网，可直接桥接/DHCP/VLAN | 内核代码量大（约 10–15k 行），开发周期长 |
| 数据面零用户态切换，延迟低 | 需要 WHQL/EV 签名；BSOD 风险高 |
| 可用 PLX DMA，吞吐接近 Linux | 调试困难；协议错误会蓝屏 |
| 可复用 NDIS 卸载/统计/电源管理 | 需要处理 NDIS 版本、RSS、暂停/恢复等 |

**实现路线选择**

| 路线 | 说明 | 取舍 |
|---|---|---|
| B1 直接写 NDIS miniport | 自己实现 virtio-net 前后端 + NDIS | 可控但工作量大 |
| B2 移植 NetKVM | 用现成 virtio-net NDIS 驱动，替换底层 virtio 传输为 VOP | 复用度高，但 NetKVM 假定标准 virtio PCI，需要适配层 |
| B3 内核 VOP + 用户态 NDIS 代理 | 不现实；NDIS 不能用户态 | 排除 |

### 7.5 两条方案对比

| 维度 | A：用户态引擎 | B：内核 virtio/NDIS |
|---|---|---|
| 内核代码量 | 小（~2k） | 大（~10–15k） |
| 用户态代码量 | 大（~8–10k） | 小 |
| 网络层次 | L3（Wintun）或 L2（TAP） | L2（NDIS） |
| 桥接/DHCP | Wintun 不行；TAP 可以 | 原生可以 |
| 吞吐/延迟 | 低/高（拷贝 + 切换） | 高/低（DMA） |
| 蓝屏风险 | 极低 | 高 |
| 签名/认证 | 仅 vcawf.sys；Wintun 已签名 | 驱动需 EV/WHQL |
| 调试 | 用户态调试器 | WinDbg/内核调试 |
| 块后端 | 用户态文件 I/O | 可内核 DMA 加速 |
| 适合阶段 | MVP / 功能验证 | 产品化 / 高性能 |

**建议**：先用 A 打通「节点启动 + 静态 IP + ping + SSH」，块后端也用用户态；等协议稳定后，再把 net 数据面迁到 B（或只把 vring/DMA 下沉到内核，协议仍在用户态，作为 A/B 混合）。

### 7.6 MVP 里程碑

| 阶段 | 目标 | 验收 | 依赖 |
|---|---|---|---|
| P0 | vcawf.sys 映射 BAR/APER，用户态读 SPAD/DP，LBP 启动节点 | 节点控制台出字（若走现有 LBP） | §6 T0–T5 |
| P1 | 用户态创建 net 设备（2 队列、1024 深度、DP 槽），节点 `eth0` 出现 | 节点 `ip link` 看到 eth0 | T6–T13 |
| P2 | Wintun + 节点静态 IP + host 路由/NAT | 双向 ping、SSH | P1 |
| P3 | 用户态块后端服务镜像，节点 `/dev/vcablk0` 可读写 | `dd` 读写校验 | T1–T8 |
| P4 | TAP + bridge（如需 DHCP/L2） | 节点 DHCP 拿到地址、广播可达 | P2 |
| P5 | 性能优化：common buffer 池、批量门铃、可选 PLX DMA | 吞吐/延迟达标 | P2/P3 |

### 7.7 必须保持的协议不变量（Windows 侧）

| # | 不变量 | 依据 |
|---:|---|---|
| 1 | DP 4 KiB、magic `0xC0011DEA`、version `0x6` | `M/common/vca_dev_common.h:267-272` |
| 2 | 设备槽从偏移 184 开始，步长 208；card/host 两份视图 | `M/vop/vop_vringh.c:255-269`、复算 |
| 3 | 每队列 1024 项、vring 4 KiB 对齐、desc 16 B、avail/used 布局 | `M/common/vca_dev_common.h:169-190`、`M/vca_virtio/uapi/vca_virtio_ring.h:143-158` |
| 4 | net 固定 2 队列；num_vq≠2 会被 card 拒绝 | `M/vop/vop_main.c:663-666` |
| 5 | 只 advertise 24/30；SEND 队列清 DMA_MAP，RECV 置位 | `A/vcassd_virtio_backend.h:83-86`、`M/vop/vop_main.c:433-444` |
| 6 | 10 B net 头 + 2 描述符；头不传输；载荷首字节 offset | `M/vop/vop_common.c:875-885`、`M/vca_virtio/vca_virtio_net.c:1831-1835` |
| 7 | 接收缓冲 ≥ 帧长 + 191 B；offset≤127；DMA 目的 64 B 对齐 | `M/vop/vop_common.c:56-62`、`892-906` |
| 8 | kvec ring 三个尺寸类、used 环；门铃节流 2/4 ms | `M/vop/vop_kvec_buff.h:38`、`M/vop/vop_kvec_buff.c:60-63` |
| 9 | 块 512 B 扇区、请求 32 B、完成 8 B、请求环 1024/完成环 32 | `M/blockio/vcablk_common/vcablk_common.h:31-57`、`M/blockio/vcablk/vcablk_disk.h:48-52` |
| 10 | 块设备页 version 0x04、magic 0xB10CBACE、reinit 握手 | `M/blockio/vcablk_common/vcablk.h:26`、`M/blockio/vcablk_bcknd/vcablk_bcknd.c:44`、`644-732` |
| 11 | 门铃写入必须有序；INTx 共享，ISR 读 DBIC 为 0 必须放行 | `00-architecture.md` §5.3、`M/plx87xx/plx_intr.c:493-512` |

### 7.8 Windows 侧高风险点

| 风险 | 表现 | 缓解 |
|---|---|---|
| 用户态 MMIO 顺序 | 门铃丢失/节点无响应，不蓝屏 | `MemoryBarrier()`；关键写走 IOCTL；单线程门铃 |
| 共享内存缓存属性 | card 看不到更新或看到旧数据 | `PAGE_NOCACHE`；写后 `KeMemoryBarrier`/`MemoryBarrier` |
| 物理地址获取 | card DMA 写错地址 | 只用 common buffer，不把普通用户页地址给 card |
| 低 16 MiB DMA 限制 | PLX DMA 异常 | 分配时避开低 16 MiB；检查 `CHECK_DMA_ZONE` 条件 |
| 65 KiB MTU/缓冲 | 大包 `-ENOSPC`、丢包 | 预留 64 个 65 KiB BIG 缓冲；或统一降 MTU |
| Wintun L3 | 节点 DHCP 失败 | 静态 IP + 路由；或改 TAP |
| 共享 INTx | 中断风暴/丢中断 | ISR 正确 ack；work item 转发；事件合并 |
| 设备页地址变化 | 节点重启后块后端仍指向旧页 | 按 `blockio_dp` 变化重新映射（`M/blockio/vcablk_bcknd/vcablk_bcknd.c:283-300`） |
| 节点复位 | kvec/vring 状态残留 | 按 `vdev_reset`/`host_ack`/`destroy_devpage` 清理（`M/vop/vop_main.c:199-222`、`M/blockio/vcablk/vcablk.c:387-403`） |

---

## 8. 未确认清单

| # | 项 | 原因 | 影响 |
|---:|---|---|---|
| 1 | `sizeof(struct vca_bootparam)` 的编译器精确值 | 源码未硬编码；本文按字段/对齐复算为 184 B | DP 槽偏移；Windows 必须用同一 ABI 复算并做运行时校验 |
| 2 | `vca_device_ctrl` 的精确大小 | 复算 40 B（u64 + 11×u8 + 5 B pad + u64 + u32 + pad） | 同上 |
| 3 | 生产环境是否始终禁用 MSI | 源码显式 `goto intx`，但可能被后续版本/补丁改变 | Windows 中断模型 |
| 4 | 宿主侧 bridge 的实际创建者 | 源码只读 `bridge-interface` 名，不创建 bridge | 部署脚本/网络配置 |
| 5 | ~~节点显示输出路径~~ **已澄清** | VOP 无 fb/console；官方走节点侧 KVM/Xen + Iris Pro 直通 + QEMU `-vnc`（`apps_src/kvm_scripts/kvmsetup.sh:453-457,539`、`apps_src/xen_scripts/windows_card_gfx_vm.hvm`） | 不依赖 VOP；P6 用 VNC/RDP |
| 6 | LBP 块启动固件的完整前端行为 | 固件不在源码树；仅能从 host 侧握手推断 | 启动盘兼容性 |
| 7 | PLX A-LUT 地址翻译细节 | 属 `01-plx87xx.md` 范围 | Windows APER 映射 |
| 8 | 65 KiB MTU 下 64 个 BIG 缓冲的真实吞吐 | 取决于流量模式与回收速度；源码只给上限 | 性能/丢包 |
| 9 | `vca_virtio_net` 在 host 侧的 ethtool/offload 行为 | 未逐项验证 | Windows 对标 |
| 10 | Wintun 对 65521 MTU/DHCP 的支持 | 第三方驱动行为，未在本源码树 | 方案 A 网络选型 |

---

## 附录 A · 关键常量速查

| 常量 | 值 | 证据 |
|---|---:|---|
| `VCA_DP_SIZE` | 4096 | `M/common/vca_dev_common.h:268` |
| `VCA_MAGIC` | 0xC0011DEA | 同上 270 |
| `VCA_PROTOCOL_VERSION` | 0x6 | 同上 272 |
| `VCA_VIRTIO_RING_ALIGN` | 4096 | 同上 169 |
| `VCA_MAX_VRINGS` | 4 | 同上 174 |
| `VCA_MAX_CONFIG_LEN` / `FEATURE_LEN` | 16 / 16 | 同上 179/184 |
| `VCA_VRING_ENTRIES` | 1024 | 同上 190 |
| `VCA_MAX_DESC_BLK_SIZE` | 256 | 同上 199 |
| `KVEC_BUF_NUM` | 3 | `M/vop/vop_kvec_buff.h:38` |
| `SEND_ALIGN_OVERHEAD_SIZE` | 191 | `M/vop/vop_common.c:62` |
| `PLX_DMA_ALIGN_BYTES` | 64 | `M/vop/vop_common.c:56` |
| `DMA_MAX_OFFSET` | 127 | `M/vop/vop_common.c:57` |
| `VOP_INT_DMA_BUF_SIZE` | 64 KiB | `M/bus/vop_bus.h:43` |
| `SECTOR_SIZE` | 512 | `M/blockio/vcablk_common/vcablk_common.h:31` |
| `VCA_BLK_VERSION` | 0x04 | `M/blockio/vcablk_common/vcablk.h:26` |
| `VCABLK_QUEUE_REQUESTS_NUMS` | 1024 | `M/blockio/vcablk/vcablk_disk.h:51` |
| `VCABLK_QUEUE_ACK_NUMS` | 32 | 同上 52 |
| `MAX_PACKET_LEN` / `_JUMBO` / `_BIG` | 1774 / 9274 / 65810 | `M/vca_virtio/vca_virtio_net.c:50-52` |
| 节点 MTU | 65521 | `A/vca_defs.h:85` |

## 附录 B · 关键 file:line 索引

| 主题 | 位置 |
|---|---|
| DP 分配/SPAD | `M/plx87xx/plx_main.c:118-130`、`M/plx87xx/plx_hw.c:1807-1812` |
| bootparam 初始化 | `M/plx87xx/plx_boot.c:72-86` |
| device page 拷贝/槽位 | `M/vop/vop_vringh.c:239-292` |
| vring 布局宏 | `M/vca_virtio/uapi/vca_virtio_ring.h:143-158` |
| card vring 分配 | `M/vop/vop_main.c:409-493` |
| host vring 分配 | `M/vop/vop_vringh.c:794-861` |
| kvec 环初始化 | `M/vop/vop_kvec_buff.c:210-292` |
| 跨侧写 | `M/vop/vop_common.c:866-940` |
| 跨侧读 | `M/vop/vop_common.c:629-686` |
| net 队列/探测 | `M/vca_virtio/vca_virtio_net.c:1576-1650`、`1721-1922` |
| net RX offset | `M/vop/vop_common.c:787-830`、`M/vca_virtio/vca_virtio_net.c:442-449` |
| VOP 热插拔 | `M/vop/vop_main.c:904-929` |
| 块设备页 | `M/blockio/vcablk_common/vcablk_common.h:121-144` |
| 块前端建环 | `M/blockio/vcablk/vcablk.c:215-297` |
| 块前端请求 | `M/blockio/vcablk/vcablk_disk.c:425-524` |
| 块后端请求 | `M/blockio/vcablk_bcknd/vcablk_bcknd_disk.c:555-731` |
| 块后端传输 | `M/blockio/vcablk_bcknd/vcablk_bcknd_disk.c:376-528` |
| 镜像文件 I/O | `M/blockio/vcablk_bcknd/vcablk_bcknd_media.c:50-163` |
| 块页握手 | `M/blockio/vcablk_bcknd/vcablk_bcknd.c:283-433`、`644-756` |
| 用户态 ADD_DEVICE | `A/vcassd_virtio_backend.c:26-48` |
| 用户态镜像控制 | `A/vca_blockio_ctl.cpp:143-222` |
| 启动顺序 | `A/vcactrl.cpp:2038-2087`、`2244-2266` |
| 节点网络脚本 | `A/vcactrl.cpp:1698-1730` |
