# 02 · LBP 启动协议与节点生命周期

> 适用对象：Intel VCA 2（ValleyVista VV / MonteVista MV，PLX 87xx 交换机）Windows 移植工程。
> 本文只描述**主机侧看到的**协议与状态，节点 BIOS / 节点 OS 的内部实现不展开。

## 0. 文档约定

### 0.1 源码基线（只读）

| 简称 | 绝对路径 | 说明 |
|---|---|---|
| `DRV` | `<repo>\src\modsrc\vca` | Linux 内核驱动源码根 |
| `USR` | `<repo>\apps_src\src` | 用户态 vcactl / vca_config_parser |

文中 `plx87xx/plx_lbp.c:282` 形式均相对于 `DRV`；`vcactrl.cpp:1368` 相对于 `USR`。

### 0.2 两个"侧"

| 术语 | 含义 | 代码判据 |
|---|---|---|
| 主机侧 / E5 侧 | x86 宿主，PLX 的 virtual side | `link_side == 0`（`plx87xx/plx_hw.c:398`） |
| 节点侧 / i7 侧 / card side | VCA 计算节点，PLX 的 link side | `link_side == 1` |

主机侧注册 `vca_csm`（状态管理）+ `vca_mgr`（复位/电源，CPU2 另有 `vca_mgr_extd`）+ blockio 后端；节点侧注册 `vca_csa`（状态代理）+ vop + blockio 前端（`plx87xx/plx_main.c:317-371`）。

### 0.3 三条最重要的结论（先看这里）

| # | 结论 | 依据 |
|---|---|---|
| 1 | LBP 只有**一个**异步事件（doorbell 0），其余全部靠 1 ms 轮询 SPAD；轮询粒度不可省 | `plx87xx/plx_lbp_ifc.h:210`、`plx87xx/plx_intr.c:372-380`、`plx87xx/plx_lbp.c:149-160` |
| 2 | 启动镜像的目标地址**由节点 BIOS 分配**并回填到 SPAD DATA_HIGH:LOW，主机不指定地址、不校验内容、不分块确认 | `plx87xx/plx_lbp.c:479-506` |
| 3 | 握手失败时主机只把 `E5_READY` 写回 `NOT_READY`，**不会**自动复位；恢复必须走"GPIO 复位 + 等 link + 重新握手" | `plx87xx/plx_lbp.c:382-387`、`vcactrl.cpp:1377-1392` |

---

## 1. 状态机

### 1.1 状态来源

节点的"状态"不是多个标志位叠加，而是 SPAD index 2（`i7_READY`）里**一个 24 bit 的数值**；节点侧驱动用 `plx_lbp_set_state()` 整值覆写（`plx87xx/plx_lbp.c:1046-1140`），主机侧用 `plx_lbp_get_state()` 整值匹配（`plx87xx/plx_lbp.c:967-1044`）。

| 枚举 | 字符串（sysfs） | SPAD `i7_READY.ready` | 语义 | 谁写 |
|---|---|---|---|---|
| `VCA_BIOS_DOWN` | `bios_down` | `0x000000` | BIOS 未运行 / 刚复位 | 主机 `reset_stop`、节点 |
| `VCA_BIOS_UP` | `bios_up` | `0x000001` | BIOS 起来了，可握手 | 节点 BIOS |
| `VCA_BIOS_READY` | `bios_ready` | `0x000002` | 握手完成 | 节点 BIOS |
| `VCA_BUSY` | `busy` | `0x000004` | 忙 | 节点 |
| `VCA_BOOTING` | `booting` | `0x000008` | 正在引导 OS | 节点 BIOS |
| `VCA_FLASHING` | `flashing` | `0x000010` | 正在刷 BIOS | 节点 BIOS |
| `VCA_DONE` | `done` | `0x000020` | 命令完成 | 节点 BIOS |
| `VCA_ERROR` | `error` | `0x000040` 或 `0x000080` | UEFI / 通用错误 | 节点 BIOS、主机 probe |
| `VCA_OS_READY` | `os_ready` | `0x000100` | OS 驱动已起 | 节点驱动 |
| `VCA_NET_DEV_READY` | `net_device_ready` | `0x000200` | 网络就绪（boot 完成的判据） | 节点驱动 |
| `VCA_NET_DEV_UP` | `net_device_up` | `0x000400` | 网卡 up（VcaAgent 不可用） | 节点驱动 |
| `VCA_NET_DEV_DOWN` | `net_device_down` | `0x000800` | 网卡 down | 节点驱动 |
| `VCA_NET_DEV_NO_IP` | `net_device_no_ip` | `0x001000` | 无 IP | 节点驱动 |
| `VCA_DRV_PROBE_DONE` | `drv_probe_done` | `0x002000` | 节点侧 virtio 探测完成 | 节点驱动 |
| `VCA_DRV_PROBE_ERROR` | `drv_probe_error` | `0x002080` | `0x2000` + `0x80` | 节点驱动 |
| `VCA_DHCP_IN_PROGRESS` | `dhcp_in_progress` | `0x004000` | DHCP 中 | 节点驱动 |
| `VCA_DHCP_DONE` | `dhcp_done` | `0x008000` | DHCP 完成 | 节点驱动 |
| `VCA_DHCP_ERROR` | `dhcp_error` | `0x008080` | `0x8000` + `0x80` | 节点驱动 |
| `VCA_NFS_MOUNT_DONE` | `nfs_mount_done` | `0x010000` | NFS 挂载完成 | 节点驱动 |
| `VCA_NFS_MOUNT_ERROR` | `nfs_mount_error` | `0x010080` | `0x10000` + `0x80` | 节点驱动 |
| `VCA_LINK_DOWN` | `link_down` | `0x040000` | 节点软件声明 down | 节点驱动（注意 `set_state` 无此 case，见注意 4） |
| `VCA_BOOTING_BLOCKIO` | `booting` | `0x020000` | 从块设备引导 | 节点 BIOS |
| `VCA_OS_REBOOTING` | `os_rebooting` | `0x080000` | OS 正在重启 | 节点驱动 |
| `VCA_AFTER_REBOOT` | `waiting_for_boot` | `0x100001` | `UP` 位 + `AFTER_REBOOT` 位 | 节点驱动 |
| `VCA_POWER_DOWN` | `power_off` | `0x200000` | 节点已断电 | 主机 csm ioctl |
| `VCA_POWERING_DOWN` | `powering_down` | `0x400000\|0x000800` | 正在断电（必须带 `NET_DEV_DOWN` 位） | 节点/主机 |
| `VCA_RESETTING` | `resetting` | 无（合成态） | 主机 `lbp_resetting` 为真 | 主机 |

位定义见 `plx87xx/plx_lbp_ifc.h:39-66`；字符串表见 `common/vca_common.h:126-152`。

> 注意 1：`plx_lbp_get_state()` 用 `switch(status)` 做**精确等值**匹配；只有 `ERROR`、`AFTER_REBOOT`、`POWERING_DOWN|NET_DEV_DOWN` 等少数组合被识别。`default` 里还有一个兜底：只要置了 `POWER_DOWN(0x200000)` 位就返回 `VCA_POWER_DOWN`；否则打印 unknown 并返回 `VCA_ERROR`（`plx87xx/plx_lbp.c:1032-1043`）。
> 注意 2：`VCA_RESETTING` 不是 SPAD 值，是主机 `xdev->lbp_resetting` 的合成态（`plx87xx/plx_lbp.c:973-974`）。
> 注意 3：非量产卡（POC/RDK）直接返回 `VCA_OS_READY`，整套 LBP 逻辑被旁路（`plx87xx/plx_lbp.c:970-971`）。
> 注意 4：`plx_lbp_set_state()` 的 switch **没有 `VCA_LINK_DOWN` 分支**，节点驱动若调用它设置 link_down 会得到 `LBP_BAD_PARAMETER_VALUE`（`plx87xx/plx_lbp.c:1133-1134`）。节点实际如何写入 `0x40000` 「未确认」。

### 1.2 ASCII 状态图（主机视角）

启动主路径（到 running 为止）：

```
        [link down]
             | link 训练完成 Gen3 xN
             v
        [power_off 0x200000]
             | pwrbtn-short / first_boot_mgr 上电
             v
        [bios_down 0x000000]
             | BIOS 写 i7_READY = UP(0x1)
             v
        [bios_up 0x000001]
             | LBP 握手（§4）
             v
        [bios_ready 0x000002]
             | MAP_RAMDISK + BOOT_RAMDISK / BOOT_BLOCK_IO
             v
        [booting 0x8 / booting_blkio 0x20000]
             | 节点 OS 启动
             v
        [os_ready 0x100] --> [net_device_ready 0x200]
```

运行态的四种退出方式：

```
        [os_ready / net_device_ready]   ← running
           |          |            |            |
      pwrbtn-long  reset(GPIO)  os-reboot   os-shutdown
      (长按 5.2s)  (脉冲 24ms)  (agent 7)   (agent 6)
           |          |            |            |
           v          v            v            v
   [powering_down] [resetting] [os_rebooting] [powering_down]
           |       -> bios_down   (0x80000)         |
           v          |            |                v
      [power_off]     |       [after_reboot]   [power_off]
                      |        (0x100001)
                      v            |
                  [bios_up] <------+ 重新握手
```

### 1.3 主机侧生命周期调用链

| 阶段 | 内核入口 | 关键动作 |
|---|---|---|
| 枚举 | `plx_probe` | 映射 BAR、A-LUT、RID LUT、中断（`plx87xx/plx_main.c:885-1078`） |
| 初始化 LBP | `plx_lbp_init` | 仅量产卡 + 主机侧；写 `E5_READY=NOT_READY`，申请 doorbell 0（`plx87xx/plx_lbp.c:93-137`、`plx87xx/plx_main.c:994-1004`） |
| 上电对齐 | `plx_first_boot_mgr` | 仅 MV；3 轮"长按+短按+等 link"（`plx87xx/plx_main.c:834-875`） |
| 启动 | `vcactl boot` → `prepare_cpu` → `LBP_BOOT_RAMDISK` | 设超时参数、等 link、握手、取 MAC、对时、传镜像（`vcactrl.cpp:2101-2280`） |
| 运行 | `CSM_START` | 注册 vop、使能中断、写 DP 地址（`plx87xx/plx_hw_ops_vca_csm.c:44-83`） |
| 复位 | `vcactl reset` → `VCA_RESET` | `stop_csm` + GPIO 脉冲（`vcactrl.cpp:1081-1097`） |
| 重启/关机 | `vcactl reboot` / `os-shutdown` | agent 命令经 csa 通道（`vcactrl.cpp:3549-3587`） |

---

## 2. SPAD 布局

### 2.1 地址计算

| 项 | 值 | 依据 |
|---|---|---|
| SPAD 基址 | `0xC6C`（`PLX_SPAD0`） | `plx87xx/plx_hw.h:60` |
| 步长 | 4 字节，共 8 个（index 0..7） | `plx87xx/plx_hw.c:676-700` |
| 所在 BAR | BAR0（`PLX_MMIO_BAR = 0`） | `plx87xx/plx_hw.h:51` |
| 偏移公式 | `reg_base + 0xC6C + idx*4` | `plx87xx/plx_hw.c:680`、`plx87xx/plx_hw.c:695` |
| `reg_base` | `0x3E000 - port_id*0x2000 + link_side*0x1000` | `plx87xx/plx_hw.c:330-332` |
| `port_id` / `link_side` | PLX 配置空间 `0xC8C`，bit31=link_side、bit0=port_id | `plx87xx/plx_hw.h:61`、`plx87xx/plx_hw.c:393-401` |

示例（port 0）：

| 侧 | reg_base | SPAD0 | SPAD2 | SPAD7 |
|---|---|---|---|---|
| 主机（link_side=0） | `0x3E000` | `0x3EC6C` | `0x3EC74` | `0x3EC88` |
| 节点（link_side=1） | `0x3F000` | `0x3FC6C` | `0x3FC74` | `0x3FC88` |

port 1 时 base 分别减 `0x2000`（主机 `0x3C000`、节点 `0x3D000`）。

### 2.2 字段表

| idx | 偏移(rel reg_base) | 名称 | 宽度/结构 | 含义 | 主机侧 | 节点侧 |
|---|---|---|---|---|---|---|
| 0 | `0xC6C` | `BOOTPARAM_ADDR_LOW` / `PLX_DPLO_SPAD` | u32 | device page（bootparam）物理地址低 32 位 | **写**（probe 时） | 读 |
| 1 | `0xC70` | `BOOTPARAM_ADDR_HIGH` / `PLX_DPHI_SPAD` | u32 | 同上，高 32 位 | **写** | 读 |
| 2 | `0xC74` | `i7_READY` | bitfield 24+8 | 节点状态 + 协议版本 | 读；异常时写 DOWN/ERROR | **写**（状态机主体） |
| 3 | `0xC78` | `E5_READY` | struct `plx_lbp_e5_ready` | 主机握手应答 | **写** | 读 |
| 4 | `0xC7C` | `i7_CMD` | `{cmd:16, param:16}` | 主机下发的命令 | **写** | 读→处理后清 0 |
| 5 | `0xC80` | `DATA_LOW` | u32 | 多路复用数据低半 | 读写 | 读写 |
| 6 | `0xC84` | `DATA_HIGH` | u32 | 多路复用数据高半 | 读写 | 读写 |
| 7 | `0xC88` | `i7_ERROR` | u32 | BIOS 错误码 | 读 / 清 0 | **写** |

枚举定义：`plx87xx/plx_lbp_ifc.h:26-36`；DP 地址写入：`plx87xx/plx_hw.c:1810-1811`（`plx_set_dp_addr` 被 `plx_dp_notify` 调用，`plx87xx/plx_main.c:138-154`）。

> **别名坑**：SPAD0/1 同时是"bootparam 地址"和"device page 地址"，两者就是同一块内存；`plx_bootparam_init()` 写的 `magic=0xC0011DEA`、`version_host=6` 是节点侧校验依据（`plx87xx/plx_boot.c:70-86`、`common/vca_dev_common.h:270-272`）。
> **冲突坑**：`PLX_HSDB_SPAD` 也等于 2，非量产卡走 deferred-handshake 时用它（`plx87xx/plx_hw.h:135-143`、`plx87xx/plx_main.c:495-497`）。量产卡与 LBP 的 `i7_READY` 互斥复用，移植时不可同时启用两条路径。

### 2.3 `i7_READY`（SPAD2）位定义

| bit | 掩码 | 名称 | 含义 |
|---|---|---|---|
| 0 | `0x1` | `i7_UP` | BIOS 已启动，可握手 |
| 1 | `0x2` | `i7_READY` | 握手完成 |
| 2 | `0x4` | `i7_BUSY` | 忙 |
| 3 | `0x8` | `i7_BOOTING` | 引导中 |
| 4 | `0x10` | `i7_FLASHING` | 刷写中 |
| 5 | `0x20` | `i7_DONE` | 命令完成 |
| 6 | `0x40` | `i7_UEFI_ERROR` | UEFI 错误 |
| 7 | `0x80` | `i7_GENERAL_ERROR` | 通用错误 |
| 8 | `0x100` | `i7_OS_READY` | OS 就绪 |
| 9 | `0x200` | `i7_NET_DEV_READY` | 网络就绪 ← **boot 成功判据** |
| 10 | `0x400` | `i7_NET_DEV_UP` | 网卡 up |
| 11 | `0x800` | `i7_NET_DEV_DOWN` | 网卡 down |
| 12 | `0x1000` | `i7_NET_DEV_NO_IP` | 无 IP |
| 13 | `0x2000` | `i7_DRV_PROBE_DONE` | 节点驱动探测完成 |
| 14 | `0x4000` | `i7_DHCP_IN_PROGRESS` | DHCP 中 |
| 15 | `0x8000` | `i7_DHCP_DONE` | DHCP 完成 |
| 16 | `0x10000` | `i7_NFS_MOUNT_DONE` | NFS 挂载完成 |
| 17 | `0x20000` | `i7_BOOTING_BLOCK_IO` | 块设备引导中 |
| 18 | `0x40000` | `i7_SOFTWARE_NODE_DOWN` | 软件声明 down |
| 19 | `0x80000` | `i7_OS_REBOOTING` | OS 重启中 |
| 20 | `0x100000` | `i7_AFTER_REBOOT` | 重启后的标记 |
| 21 | `0x200000` | `i7_POWER_DOWN` | 已断电 |
| 22 | `0x400000` | `i7_POWERING_DOWN` | 断电中 |

高 8 bit（bit24..31）是协议版本：`major:4 | minor:4`，当前版本 `1.2 = 0x12`（`plx87xx/plx_lbp_ifc.h:88-101`、`plx87xx/plx_lbp.h:24`）。

### 2.4 `E5_READY`（SPAD3）

| 字段 | bit | 含义 |
|---|---|---|
| `ready` | 7:0 | `0`=NOT_READY，`1`=WAITING_FOR_IRQ，`2`=READY |
| `CPUID` | 15:8 | 主机 csm 设备序号（`xdev->vca_csm_dev->index`） |
| `pci_slot_id` | 23:16 | `PCI_SLOT(devfn)` |
| `ntb_port_id` | 31:24 | `xdev->port_id` |

定义于 `plx87xx/plx_lbp_ifc.h:104-118`，填充逻辑见 `plx87xx/plx_lbp.c:300-319`。

### 2.5 `i7_CMD`（SPAD4）与 `param`

`{cmd:16, param:16}`（`plx87xx/plx_lbp_ifc.h:173-181`）。注释明确"改值前必须与 BIOS 团队确认"（`plx87xx/plx_lbp_ifc.h:121`）。

| cmd | 值 | param | 用途 |
|---|---|---|---|
| `CMD_INVALID` | 0 | - | 空闲（节点消费后清 0） |
| `CMD_BOOT_LOADER` | 1 | 0 | 从 USB 引导（`plx_lbp_boot_from_usb`） |
| `CMD_MAP_RAMDISK` | 2 | `BAR23`(1)/`BAR45`(2) | 让 BIOS 分配 ramdisk 空间 |
| `CMD_UNMAP_RAMDISK` | 3 | 同上 | 释放（当前 `OLD_BIOS` 未启用） |
| `CMD_BOOT_RAMDISK` | 4 | 0 | 从已映射内存引导 |
| `CMD_FLASH_FW` | 5 | 0 | 刷 MAC/固件 |
| `CMD_FLASH_BIOS` | 6 | 0 | 刷 BIOS / 清 SMB 日志 |
| `CMD_FLASH_OS` | 7 | 0 | 未使用 |
| `CMD_GET_MAC_ADDR` | 8 | 0 | 读节点 MAC |
| `CMD_SET_TIME` | 9 | 时区分钟 | 对时 |
| `CMD_SET_PARAM` | 10 | 参数 id | 写 BIOS 参数 |
| `CMD_GET_PARAM` | 11 | 参数 id | 读 BIOS 参数 |
| `CMD_CLEAR_ERROR` | 12 | 0 | 清错误 |
| `CMD_BOOT_BLOCK_IO` | 13 | 0 | 从 vcablk0 引导 |

### 2.6 `DATA_LOW/HIGH`（SPAD5/6）按命令复用

| 场景 | 方向 | 内容 |
|---|---|---|
| 握手 step3 | 节点→主机 | `DATA_LOW` = 节点 DDR 大小（MB） |
| 握手 step4 | 主机→节点 | `DATA_LOW/HIGH` = CPUID（64 位，实际只用低 32） |
| `MAP_RAMDISK` 请求 | 主机→节点 | `DATA_LOW` = `ceil(img_size/1MiB)`，`DATA_HIGH=0` |
| `MAP_RAMDISK` 应答 | 节点→主机 | `DATA_HIGH:LOW` = 分配到的物理地址（64 位） |
| `GET_MAC_ADDR` | 节点→主机 | `DATA_HIGH[31:0]` = MAC[0..3]，`DATA_LOW[15:0]` = MAC[4..5] |
| `SET_TIME` | 主机→节点 | `DATA_HIGH:LOW` = 打包的 64 位时间 |
| `SET/GET_PARAM` | 双向 | 64 位参数值；`CPU_MAX_FREQ_NON_TURBO` 时高位强制 0 |
| 恢复信息读取 | 节点→主机 | `DATA_LOW` bit0=`GOLD_IMAGE`、bit1=`TERM_TRIP`、bit2=`POWER_BUTTON_OVERRIDE` |
| `BOOT_BLOCK_IO` 后 | 节点→主机 | `DATA_HIGH:LOW` = blockio device page 物理地址 |

依据：`plx87xx/plx_lbp.c:356-360`、`plx87xx/plx_lbp.c:479-506`、`plx87xx/plx_lbp.c:1222-1223`、`plx87xx/plx_lbp.c:1277-1280`、`plx87xx/plx_lbp.c:1506-1507`、`plx87xx/plx_lbp_ifc.h:263-267`、`plx87xx/plx_lbp.c:666-681`。

### 2.7 `i7_ERROR`（SPAD7）错误码

| 值 | 名称 | 含义 |
|---|---|---|
| 0 | `NO_ERROR` | 无错 |
| 1 | `ALLOCATE_RAMDISK` | 分配 ramdisk 失败 |
| 2 | `MAP_RAMDISK` | 映射失败 |
| 3 | `BOOT_RAMDISK` | 引导失败 |
| 4 | `SET_PARAM` | 参数设置失败 |
| 5 | `BOOT_BLOCK_IO` | 块设备引导失败 |

定义：`plx87xx/plx_lbp_ifc.h:197-205`；消费者：各命令 `exit` 分支（如 `plx87xx/plx_lbp.c:565-571`）。

---

## 3. 启动镜像格式与传输

### 3.1 格式

| 项 | 结论 | 依据 |
|---|---|---|
| 镜像内容 | **不透明 blob**；驱动不解析、无头部、无 CRC、无签名校验 | `plx87xx/plx_lbp.c:428-574`（全程只有 `copy_from_user` + DMA） |
| 组成 | 引导镜像（惯例上是 EFI loader + 内核 + initrd 的组合，但主机不解析，具体格式由节点 BIOS/EFI 解释）「未确认」 | 同上（主机无解析代码） |
| 大小上限 | 用户态限制 256 MB（`IMG_MAX_SIZE`） | `vca_defs.h:49` |
| 对齐/粒度 | 分配按 **1 MiB 向上取整** | `plx87xx/plx_lbp.c:481` |
| 目标地址 | **由节点 BIOS 决定并回填**，主机不指定 | `plx87xx/plx_lbp.c:503-506` |

> 未确认：BIOS 是否在 `BOOT_RAMDISK` 前对镜像做完整性校验；主机侧代码没有任何校验路径。

### 3.2 传输步骤

| 步 | 主机动作 | 寄存器 | 完成判据 | 超时 |
|---|---|---|---|---|
| 0 | 前置：节点必须 `i7_READY == 0x2`；A-LUT 存在时函数自行 `plx_a_lut_peer_enable` | SPAD2 / A-LUT | 精确等于 READY | 无（立即失败） |
| 1 | 分配中转缓冲：优先 2 MiB 大页，失败退 4 KiB | 无 | `dma_alloc_coherent` 成功 | 无 |
| 2 | 写分配大小（MB） | `DATA_LOW`=ceil(size/1MiB)，`DATA_HIGH`=0 | - | - |
| 3 | 发 `MAP_RAMDISK`（param=`BAR23`） | `i7_CMD` | 轮询到 `DONE(0x20)` 或 `ANY_ERROR` | `i7_alloc_timeout_ms` |
| 4 | 读回目标物理地址 | `DATA_HIGH:LOW` | - | - |
| 5 | 循环拷块：`copy_from_user` → 2 MiB/4 KiB → `plx_ioremap` 翻译 → DMA memcpy | 无（直接写节点内存） | 每块 DMA 完成；**无节点 ACK** | 无（由用户态整体超时兜底） |
| 6 | 发 `BOOT_RAMDISK` | `i7_CMD` | 轮询到 `BOOTING(0x8)` **或** `OS_READY(0x100)` **或** `ANY_ERROR` | `i7_cmd_timeout_ms` |
| 7 | 收尾：`CSM_START` 注册 vop、开中断、写 DP 地址 | - | - | - |

依据：`plx87xx/plx_lbp.c:447-557`、`plx87xx/plx_lbp.c:612-664`、`plx87xx/plx_hw_ops_vca_csm.c:44-83`。

### 3.3 关键代码（≤20 行）

```c
/* plx87xx/plx_lbp.c:479-491 */
alloc_size = DIV_ROUND_UP(img_size, 1024*1024);
plx_write_spad(xdev, PLX_LBP_SPAD_DATA_LOW, alloc_size);
plx_write_spad(xdev, PLX_LBP_SPAD_DATA_HIGH, 0);
plx_write_spad(xdev, PLX_LBP_SPAD_i7_CMD, cmd_map_ramdisk.value);
err = plx_lbp_wait_for_i7_state(xdev,
        PLX_LBP_i7_DONE | PLX_LBP_i7_ANY_ERROR,
        xdev->lbp.parameters.i7_alloc_timeout_ms);
```

### 3.4 传输时序图

```
host                                                        node BIOS
 |-- DATA_LOW = ceil(size/1MB), DATA_HIGH = 0 ------------->|
 |-- i7_CMD = MAP_RAMDISK(param=BAR23) -------------------->|
 |                                                          | 分配连续内存
 |<-- i7_READY |= DONE, DATA_HIGH:LOW = phys_addr ----------|   (alloc_timeout)
 |                                                          |
 |   for chunk in image:                                    |
 |     copy_from_user(buf, 2MB)                             |
 |     ioremap(phys+off) -> A-LUT 翻译                      |
 |     DMA memcpy(buf_da -> aper_pa+off) ------------------>|   (无逐块 ACK)
 |                                                          |
 |-- i7_CMD = BOOT_RAMDISK -------------------------------->|
 |<-- i7_READY = BOOTING (或 OS_READY) ---------------------|   (cmd_timeout)
 |                                                          | 后续自行引导
 |     ... 节点侧轮询到 net_device_ready 才算真正起来 ...     |
```

### 3.5 从块设备引导（blockio 路径）

| 项 | 结论 | 依据 |
|---|---|---|
| 触发 | 用户态镜像路径等于 `BLOCKIO_BOOT_DEV_NAME` 时走此路径 | `vcactrl.cpp:2156-2158`、`vcactrl.cpp:2256-2258` |
| 命令 | `CMD_BOOT_BLOCK_IO`（13） | `plx87xx/plx_lbp.c:687-688` |
| 等待 | `BOOTING_BLOCK_IO(0x20000)` / `OS_READY` / `ANY_ERROR` | `plx87xx/plx_lbp.c:710-712` |
| 引导后 | 取 `DATA_HIGH:LOW` 作为 blockio device page 地址写入 bootparam，并向 `blockio_ftb_db` 打门铃 | `plx87xx/plx_lbp.c:666-681` |

### 3.6 刷 BIOS / MAC / 清 SMB 日志

| 命令 | `i7_CMD` | 复用函数 | 完成判据 | 超时 |
|---|---|---|---|---|
| `LBP_FLASH_BIOS` | `CMD_FLASH_BIOS`(6) | `plx_lbp_flash` | `FLASHING` → 再等 `DONE` | 起刷 `cmd_timeout`；完成 **硬编码 300000 ms** |
| `LBP_UPDATE_MAC_ADDR` | `CMD_FLASH_FW`(5) | 同上 | 同上 | 同上（`i7_mac_write_timeout_ms` 实际被 `#if OLD_BIOS` 覆盖） |
| `LBP_CLEAR_SMB_EVENT_LOG` | `CMD_FLASH_BIOS`(6)（**复用**） | 同上 | 同上 | 同上 |

依据：`plx87xx/plx_lbp.c:743-822`、`plx87xx/plx_lbp.c:841-856`。刷完后未 unmap ramdisk，注释明确"当前只能通过 vcactrl 复位"（`plx87xx/plx_lbp.c:798-800`），用户态确实在刷完后复位（`vcactrl.cpp:2562-2578`）。

> 注意：完成等待时间注释写"约 10 分钟"，但代码只给 300 秒（`plx87xx/plx_lbp.c:781-783`）。移植时必须按实测放大。

---

## 4. LBP 握手时序

### 4.1 时序图

```
host (E5)                                             node BIOS (i7)
----------                                             --------------
1. i7_CMD <- INVALID(0)
2. reinit_completion(card_wait)
3. E5_READY <- WAIT_FOR_IRQ(0x01) | CPUID | slot | ntb --->
                                                     4. BIOS 运行完，i7_READY <- UP(0x1)
   <--- doorbell 0 (DBIS) ---------------------------- 5. 通知主机可握手
6. plx_lbp_interrupt_handler: complete_all(card_wait)
7. 轮询 i7_READY；要求 (val & ~AFTER_REBOOT) == UP
   否则 -ENODEV / -LBP_IRQ_TIMEOUT
8. 读 DATA_LOW = 节点 DDR 大小(MB)                  <---
9. DATA_LOW/HIGH <- CPUID, 0                        --->
10. E5_READY <- READY(0x02) | CPUID | slot | ntb    --->   wmb()
                                                     11. BIOS 轮询 E5_READY.ready == 0x02
                                                     12. i7_READY <- READY(0x2)
13. 轮询 (i7_READY & 0x2) != 0                      <---   (timeout = i7_irq_timeout_ms)
14. 若成功：GET_PARAM x5（BIOS 日期/版本/SGX/GPU aperture/TDP）
15. 若失败：E5_READY <- NOT_READY(0x00) | slot | ntb
```

依据：`plx87xx/plx_lbp.c:282-388`、`plx87xx/plx_lbp.c:82-91`、`plx87xx/plx_lbp.c:182-244`。

### 4.2 分步说明

| 步 | 代码位置 | 说明 |
|---|---|---|
| 清 CMD | `plx87xx/plx_lbp.c:322` | 防止上轮残留命令被 BIOS 误消费 |
| 重置完成量 | `plx87xx/plx_lbp.c:325-329` | 每次握手前 `reinit_completion` |
| 写 WAIT_FOR_IRQ | `plx87xx/plx_lbp.c:334` | 告诉 BIOS "主机在等你的门铃" |
| 等门铃 | `plx87xx/plx_lbp.c:337`、`plx87xx/plx_lbp.c:190-200` | `wait_for_completion_interruptible_timeout` |
| 校验 UP | `plx87xx/plx_lbp.c:203-209` | 只允许 `UP`，忽略 `AFTER_REBOOT` 位 |
| 版本检查 | `plx87xx/plx_lbp.c:344-353` | **只打印错误日志，不失败** |
| 读 DDR 大小 | `plx87xx/plx_lbp.c:356` | 存入 `xdev->lbp.i7_ddr_size_mb` |
| 分配 CPUID | `plx87xx/plx_lbp.c:359-360` | `DATA_LOW = csm index`，`DATA_HIGH = 0` |
| 置 READY | `plx87xx/plx_lbp.c:363-364` | 写入后 `wmb()` 保证顺序 |
| 等 BIOS ACK | `plx87xx/plx_lbp.c:367-370` | 位测试 `i7_READY & 0x2` |
| 读 BIOS 信息 | `plx87xx/plx_lbp.c:372-379` | 5 个 `GET_PARAM`，失败仅告警 |

### 4.3 门铃方向

| 方向 | 名称 | 寄存器 | 代码 |
|---|---|---|---|
| 节点 → 主机 | LBP doorbell **0** | 节点写 `DBIS`（peer 中断集） | 主机在 doorbell 0 注册回调：`plx87xx/plx_lbp.c:123-125`；`0` 被保留：`plx87xx/plx_intr.c:375` |
| 主机 → 节点 | 任意 DB（1..15） | 主机写 `reg_base + peer_intr_reg_base + PLX_DBIS` | `plx87xx/plx_hw.c:729-735` |
| 任意 → 本侧 | - | 本侧 `DBIC` 读并回写清 | `plx87xx/plx_hw.c:743-751` |

doorbell 号分配：`plx_next_db()` 从 1 开始轮转，0 永远留给 LBP（`plx87xx/plx_intr.c:372-380`）。

### 4.4 超时、重试、错误码

内核模块默认值（`plx87xx/plx_lbp.c:35-38`）：

| 参数 | 默认 | 允许范围 | 用途 |
|---|---|---|---|
| `i7_irq_timeout_ms` | 1000 | 0..300000 | 等门铃 / 等 READY |
| `i7_alloc_timeout_ms` | 1000 | 0..1000 | `MAP_RAMDISK` |
| `i7_cmd_timeout_ms` | 100 | 0..1000 | 一般命令 |
| `i7_mac_write_timeout_ms` | 1000 | 0..10000 | 刷 MAC |

范围校验见 `plx87xx/plx_lbp.c:918-945`。

用户态会覆盖为（`vca_config_parser.cpp:106-110`，下发见 `vcactrl.cpp:1451-1465`）：

| 配置项 | 默认 | 说明 |
|---|---|---|
| `link-up-timeout-ms` | 2000 | 单次 link 检查窗口 |
| `handshake-irq-timeout-ms` | **30000** | 与内核默认 1 s 差 30 倍 |
| `alloc-timeout-ms` | 100 | 很紧，BIOS 慢会失败 |
| `cmd-timeout-ms` | 1000 | 覆盖内核 100 ms |
| `mac-write-timeout-ms` | 1000 | - |

重试（用户态）：

| 常量 | 值 | 语义 | 依据 |
|---|---|---|---|
| `HANDSHAKE_RESET_TRIES` | 3 | 握手失败 → 复位 → 等 link，最多 3 轮 | `vcactrl.cpp:72`、`vcactrl.cpp:1377-1392` |
| `LINK_DOWN_RESET_TRIES` | 3 | link 未起 → 复位，最多 3 轮 | `vcactrl.cpp:65`、`vcactrl.cpp:1355-1366` |
| `AFTER_HANDSHAKE_RESET_TRIES` | 3 | 命令失败 → 复位 + 重新握手，最多 3 轮 | `vcactrl.cpp:73`、`vcactrl.cpp:1406-1445` |
| `POWER_BUTTON_TIMEOUT` | 10 s | 等按键释放 | `vcactrl.cpp:67`、`vcactrl.cpp:1172-1180` |

错误码有两套，别混：

| 层 | 枚举 | 值 |
|---|---|---|
| 节点 BIOS 写在 SPAD7 | `PLX_LBP_ERROR` | 0..5（见 §2.7） |
| 内核返回给用户态 | `vca_lbp_retval` | `LBP_STATE_OK=0`、`WRONG_STATE=1`、`IRQ_TIMEOUT=2`、`ALLOC_TIMEOUT=3`、`CMD_TIMEOUT=4`、`BAD_PARAMETER_VALUE=5`、`UNKNOWN_PARAMETER=6`、`INTERNAL_ERROR=7`、`PROTOCOL_VERSION_MISMATCH=8`、`WAIT_INTERRUPTED=9`、`BIOS_INFO_CACHE_EMPTY=10` |

依据：`common/vca_common.h:339-352`。返回约定：内核函数内部用负数中间值，最终 `return -err` 转成正的枚举值（`plx87xx/plx_lbp.c:382-387`）。

### 4.5 握手失败后的状态

| 动作 | 结果 |
|---|---|
| 写 `E5_READY = NOT_READY \| slot \| ntb` | 让 BIOS 知道握手未完成（`plx87xx/plx_lbp.c:385`） |
| `i7_READY` | **不改**，仍是 `UP` |
| 自动复位 | **没有**；必须用户态 `reset()`（`vcactrl.cpp:1384`） |
| 重试前提 | GPIO 复位 + link 重新训练 + BIOS 重新置 `UP` |

> 未确认：`wait_for_completion_interruptible_timeout` 被信号打断时（返回 `-ERESTARTSYS`）与超时同样映射成 `-LBP_IRQ_TIMEOUT`，上层无法区分（`plx87xx/plx_lbp.c:193-199`、`plx87xx/plx_lbp.c:339-341`）。

---

## 5. 上电 / 复位 / 关机

### 5.1 GPIO 寄存器与位定义

| 项 | 值 | 依据 |
|---|---|---|
| GPIO 寄存器 | BAR0 `0x624` | `plx87xx/plx_hw.c:34` |
| 语义 | **写 0 = 按下/有效，写 1 = 释放**（`signal_bit` 先 `&= ~bit`） | `plx87xx/plx_hw.c:974-996` |

| 位 | 掩码 | 名称 | 适用 |
|---|---|---|---|
| bit0 | `0x1` | `PLX_M2_RESET_BIT` | MV |
| bit1 | `0x2` | `PLX_VV_CPU0_RESET_BIT` / `PLX_MV_CPU1_RESET_BIT` | VV cpu0 / MV cpu1 |
| bit2 | `0x4` | `PLX_VV_CPU1_RESET_BIT` / `PLX_MV_CPU0_RESET_BIT` / `PLX_GOLD_BIOS_UPDATE` | 见名 |
| bit3 | `0x8` | `PLX_VV_CPU2_RESET_BIT` / `PLX_MV_CPU2_RESET_BIT` | - |
| bit4 | `0x10` | `PLX_SEL0_BIT` / `PLX_BIOS_RCV_MODE_CPU0` | 复用 |
| bit5 | `0x20` | `PLX_SEL1_BIT` / `PLX_BIOS_RCV_MODE_CPU2` | 复用 |
| bit6 | `0x40` | `PLX_SEL2_BIT` / `PLX_BIOS_RCV_MODE_CPU1` | 复用 |
| bit7 | `0x80` | `PLX_CARD_RESET_BIT` | 整卡复位 |
| bit8 | `0x100` | `PLX_CPU2_POWER_BIT` | MV |
| bit9 | `0x200` | `PLX_CPU0_POWER_BIT` | MV |
| bit10 | `0x400` | `PLX_CPU1_POWER_BIT` | MV |

定义：`plx87xx/plx_hw.h:92-123`；每组复位位表：`plx87xx/plx_hw.c:42-53`；电源位表：`plx87xx/plx_hw.c:55-59`；恢复模式位表：`plx87xx/plx_hw.c:61-65`。

MV 默认 GPIO 值 = `0x7FF`（所有复位/电源/恢复位均为 1，即释放态；`plx87xx/plx_hw.h:118-123`），只在 `PLX_CARD_RESET_BIT` 为 0（即未初始化）时写一次（`plx87xx/plx_hw.c:1042-1054`）。

### 5.2 时序常量

| 常量 | 值 | 含义 | 依据 |
|---|---|---|---|
| `MARGIN_TIME` | 8 ms | 通用余量 | `plx87xx/plx_hw.c:36` |
| `POWER_OFF_HOLD_TIME` | **5208 ms** | 长按断电（"override 5 sec"） | `plx87xx/plx_hw.c:37` |
| `POWER_OFF_PULSE_TIME` | **208 ms** | 短按 | `plx87xx/plx_hw.c:38` |
| `RESET_PULSE_TIME` | **24 ms** | 复位脉冲宽度 | `plx87xx/plx_hw.c:39` |
| `GPIO_DEF_WAIT_TIME` | **508 ms** | 写完默认 GPIO 后等待 | `plx87xx/plx_hw.c:40` |
| `RESET_GRACE_PERIOD_MS` | **2000 ms** | 复位去抖窗口 | `plx87xx/plx_device.h:226` |
| `POWER_GRACE_PERIOD_MS` | **1500 ms** | 电源去抖窗口 | `plx87xx/plx_device.h:229` |
| `LINK_WAIT_TIMEOUT` | 60 s（60×1 s） | 等 link Gen3 | `plx87xx/plx_main.c:49`、`plx87xx/plx_main.c:808-822` |
| `POWER_BUTTON_TIMEOUT_MS` | 10000 ms | vca_mgr 等"按键已开始" | `vca_mgr/vca_mgr_main.c:34`、`vca_mgr/vca_mgr_main.c:146-151` |
| `TIME_TO_POWER_DOWN_NODE_S` | 7 s | 用户态等待断电生效 | `USR vca_defs.h:58`、`vcactrl.cpp:1261` |

### 5.3 复位流程

| 步 | 动作 | 依据 |
|---|---|---|
| 1 | 用户态 `stop_csm()`（注销 vop、复位 bootparam、重排 blockio 门铃） | `vcactrl.cpp:1094`、`plx87xx/plx_hw_ops_vca_csm.c:92-135` |
| 2 | ioctl `VCA_RESET` → 内核另起 kthread（不占 ioctl 锁） | `vca_mgr/vca_mgr_main.c:94-117` |
| 3 | `plx_card_reset`：检查 2 s 去抖窗口，更新 `reset_ts` | `plx87xx/plx_hw.c:1081-1092` |
| 4 | `plx_lbp_reset_start`：拿 `lbp_lock`、置 `lbp_resetting=true` | `plx87xx/plx_lbp.c:60-66` |
| 5 | `signal_bit` 拉低 24 ms 再拉高；若释放时仍是低 → 打印 "UNEXPECTED RESET SIGNAL" | `plx87xx/plx_hw.c:967-1001` |
| 6 | `msleep(100)` | `plx87xx/plx_hw.c:1115` |
| 7 | `plx_lbp_reset_stop`：`i7_READY` 强制写 `DOWN(0)`、清 `lbp_resetting`、释放锁 | `plx87xx/plx_lbp.c:69-80` |

互锁：复位期间 `lbp_lock` 一直被持有（步骤 4→7），所有 LBP 命令（含 `send_ramdisk` 的长拷贝）会阻塞；同时 `plx_lbp_get_state/set_state` 看到 `lbp_resetting` 直接返回 `VCA_RESETTING` / `LBP_INTERNAL_ERROR`（`plx87xx/plx_lbp.c:973-974`、`plx87xx/plx_lbp.c:1052-1053`）。

去抖语义：

| 场景 | 行为 |
|---|---|
| 距上次复位 < 2000 ms 再次 `reset` | 静默忽略并告警，**不报错**（`plx87xx/plx_hw.c:1083-1090`） |
| 距上次电源操作 < 1500 ms 再查电源键 | 返回 `2`（"处于保护期"），vca_mgr 转成 `-EBUSY`（`plx87xx/plx_hw.c:1148-1153`、`vca_mgr/vca_mgr_main.c:135-139`） |
| `first_time_boot_mgr` 为真 | 拒绝复位和电源键操作（`plx87xx/plx_hw_ops_vca_mgr.c:51-54`、`:88-92`） |

### 5.4 `first_boot_mgr` 三轮重试

仅 MV（MonteVista）且主机侧、且该卡 CPU0 上下文已注册时启动（`plx87xx/plx_main.c:1016-1026`）。

```
tries = 3
while tries:
    tries -= 1
    press_power_button(node, hold=true)   # 5208 ms 长按（断电 / 对齐电源状态）
    msleep(500)
    press_power_button(node, hold=false)  # 208 ms 短按（上电）
    if wait_good_link(60 x 1s):           # Gen3 且 width != 0
        success
    else:
        log "left tries ..."
log "Node link cannot be established"  -> -ETIME
xdev->first_time_boot_mgr = false
```

依据：`plx87xx/plx_main.c:834-875`。单轮最坏耗时 ≈ 5.2 + 0.5 + 0.2 + 60 ≈ **66 s**，三轮 ≈ **198 s**；期间不允许上层复位/按电源键（见 §5.3 互锁）。

link 判定：读 `xdev->reg_base + PLX_LINK_STATUS_AND_CONTROL_REGISTER(0x78)`，要求 `width != 0` 且 `gen == 3`（`plx87xx/plx_main.c:782-800`、`plx87xx/plx_hw.h:126-131`）。注意这与 sysfs `link_state` 用的 `mmio_link_offset + 0x78` 是**两个不同的 MMIO 位置**（见 §7.1 注）。

> 未确认：注释称"长按+短按可对齐节点电源状态"，实际是断电还是上电取决于节点当时状态；三轮后仍无 link 时该 kthread 直接退出、**不会自动重试**，用户态也无法重新触发 `first_boot_mgr`，只能靠 GPIO 复位/电源键人工恢复。

### 5.5 电源键与关机

| 命令 | 用户态路径 | 内核路径 | 效果 |
|---|---|---|---|
| `pwrbtn-short` | `toggle_power_button` → `_toggle_power_button` → `press_power_button(hold=false)` | `VCA_POWER_BUTTON` → `plx_card_press_power_button`，208 ms 脉冲 | 切换电源 |
| `pwrbtn-long` | `hold_power_button` → `stop_csm` → `press_power_button(hold=true)` | 同上，5208 ms | 强制断电 |
| `os-shutdown` | `vca_agent_command(VCA_AGENT_OS_SHUTDOWN)` | csa/agent 通道 | 优雅关机 |

依据：`vcactrl.cpp:1215-1235`、`vcactrl.cpp:1273-1285`、`vcactrl.cpp:3569-3587`、`plx87xx/plx_hw.c:1173-1208`。

`press_power_button` 有两次 SPAD 写入（同一函数内）：

```c
/* vcactrl.cpp:1194-1210（节选） */
if (hold){
    csm_ioctl(cpu_fd, VCA_WRITE_SPAD_POWER_OFF, NULL);   // i7_READY = POWER_DOWN
}
if (!wait_power_button_release(d)) return false;
if (hold) {
    if (!csm_ioctl(cpu_fd, VCA_WRITE_SPAD_POWER_OFF, NULL)) return false;
}
```

SPAD 写入实现：`i7_READY = PLX_LBP_i7_POWER_DOWN (0x200000)`（`plx87xx/plx_hw_ops_vca_csm.c:432-436`）；短按上电后再写 `i7_READY = DOWN`（`vcactrl.cpp:1227-1233`、`plx87xx/plx_hw_ops_vca_csm.c:426-430`）。

> 注意：`VCA_WRITE_SPAD_POWER_BUTTON` 写的是 `DOWN(0)` 而不是 `UP(1)`，语义上只是"清状态"，真正上电由 GPIO 脉冲完成。

---

## 6. 优雅重启

### 6.1 通道组成

| 组成 | 方向 | 定义 |
|---|---|---|
| `csa_command` | 主机 → 节点 | 命令字节，`vca_agent_cmd` 枚举（`common/vca_dev_common.h:361-372`） |
| `h2c_csa_mem_db` | 主机 → 节点 | 门铃号，节点 csa probe 时写入共享页（`vca_csa/vca_csa_main.c:89-96`、`plx87xx/plx_hw_ops_vca_csa.c:129-137`） |
| `card_csa_mem_dma_addr/size` | 节点 → 主机 | 节点回传数据块的 DMA 地址/长度（`plx87xx/plx_hw_ops_vca_csa.c:58-69`） |
| `csa_finished` | 节点 → 主机 | 节点置 1 表示数据已就绪（`plx87xx/plx_hw_ops_vca_csa.c:67`） |

结构体：`common/vca_dev_common.h:119-149`。

### 6.2 时序图

```
vcactl (host user)        kernel csm                  node csa driver           VcaAgent (node user)
     |                       |                              |                         |
 os-reboot                   |                              |                         |
     |-- VCA_AGENT_COMMAND ->|                              |                         |
     |   buf[0]=7(OS_REBOOT)  | 校验 cmd 1..8                |                         |
     |                       | 校验 h2c_csa_mem_db != 0/-1  |                         |
     |                       | csa_finished=0 (去残留)      |                         |
     |                       | csa_command=7                |                         |
     |                       | plx_send_intr(h2c_csa_mem_db)|                         |
     |                       |------------------------------>| IRQ: atomic_inc + wake  |
     |                       |                              | csa_mem_show() 返回      |
     |                       |                              | "os_reboot" ----------->|
     |                       |                              |                         | 执行 reboot
     |                       |                              |<-- echo 结果写 csa_mem --|
     |                       |                              | 置 csa_finished=1        |
     |                       | 每 100 ms 轮询 csa_finished  |                         |
     |                       |<-----------------------------|                         |
     |                       | 读 card_csa_mem (DMA)        |                         |
     |<-- 返回结果 -----------|                              |                         |
```

依据：`vcactrl.cpp:3148-3194`、`plx87xx/plx_hw_ops_vca_csm.c:445-503`、`vca_csa/vca_csa_main.c:56-63`、`vca_csa/vca_csa_sysfs.c:49-125`、`plx87xx/plx_hw_ops_vca_csa.c:58-77`。

### 6.3 参数与超时

| 项 | 值 | 依据 |
|---|---|---|
| 标准命令超时 | 10 s（100 × 100 ms 轮询） | `plx87xx/plx_hw_ops_vca_csm.c:27`、`:485-488` |
| `VCA_AGENT_RENEW` 超时 | 20 s | `plx87xx/plx_hw_ops_vca_csm.c:28`、`:477-479` |
| 轮询间隔 | 100 ms | `plx87xx/plx_hw_ops_vca_csm.c:487` |
| agent 可用性判据 | `h2c_csa_mem_db != 0 && != -1` | `plx87xx/plx_hw_ops_vca_csm.c:457-461` |
| 命令合法性 | `1 <= cmd < VCA_AGENT_CMD_SIZE(9)` | `plx87xx/plx_hw_ops_vca_csm.c:438-443` |
| 节点侧等主机读取 | 2000 ms | `vca_csa/vca_csa_sysfs.c:28`、`:61-68` |

命令表：`VCA_AGENT_SENSORS=1`、`IP=2`、`IP_STATS=3`、`RENEW=4`、`VM_MAC=5`、`OS_SHUTDOWN=6`、`OS_REBOOT=7`、`OS_INFO=8`（`common/vca_dev_common.h:361-372`）。

### 6.4 用户态前置条件

| 条件 | 说明 | 依据 |
|---|---|---|
| 状态必须是 OS 相关态 | `os_ready` / `net_device_ready` / `dhcp_*` / `net_device_down` | `vcactrl.cpp:3153-3170` |
| `reboot` 禁止在 `net_device_up` | 该状态 VcaAgent 工作异常 | `vcactrl.cpp:3554-3556` |
| `os_shutdown` 在 MV + `net_device_up` 禁止 | 提示改用 `pwrbtn-short` | `vcactrl.cpp:3571-3574` |
| 返回数据长度 | `buf_size < PAGE_SIZE`，否则判为损坏 | `vcactrl.cpp:3179-3182` |

### 6.5 重启后的状态通知

节点 OS 重启时写 `i7_READY = OS_REBOOTING(0x80000)`，重启后写 `UP|AFTER_REBOOT(0x100001)`（`plx87xx/plx_lbp.c:1121-1125`）。主机的 LBP 门铃中断处理里判断：

```c
/* plx87xx/plx_lbp.c:82-91 */
i7_ready.value = plx_read_spad(xdev, PLX_LBP_SPAD_i7_READY);
if ((PLX_LBP_i7_AFTER_REBOOT | PLX_LBP_i7_UP) == i7_ready.ready)
    plx_reboot_notify();
```

`plx_reboot_notify()` 唤醒 `/proc/vca_os_reboot` 的 poll 等待者（`plx87xx/plx_procfs.c:73-77`、`:80-85`），供 `vcassd` 感知"节点重启完成，可以重新 boot"（`USR vcassd.c:204-205`）。

> 注意：该通知依赖节点在 `AFTER_REBOOT` 状态下**再打一次 doorbell 0**；若节点只改 SPAD 不打铃，主机收不到。

---

## 7. 节点状态读取

### 7.1 汇总表

| 指标 | 来源 | 具体位置/位 | 读取函数 | 依据 |
|---|---|---|---|---|
| 节点总状态 | SPAD2 `i7_READY` | 24 bit 整值 | `plx_lbp_get_state` | `plx87xx/plx_lbp.c:967-1044` |
| `net_device_ready` | SPAD2 bit9 | `0x200` | 同上 → `VCA_NET_DEV_READY` | `plx87xx/plx_lbp.c:993-994` |
| 协议版本 | SPAD2 bit31:24 | 高 4 位 major、低 4 位 minor | `plx_lbp_get_i7_status().version` | `plx87xx/plx_lbp_ifc.h:88-101` |
| PCIe link 状态 | BAR0 + `mmio_link_offset` + `0x78` | bit20..24 宽度、bit16..19 代际 | `plx_link_status` | `plx87xx/plx_hw.c:919-926` |
| link 宽度 | 同上 | `(val & 0x1F00000) >> 20`，非 Gen3 返回 0 | `plx_link_width` | `plx87xx/plx_hw.c:904-912` |
| link 寄存器偏移 | `xdev->mmio_link_offset` | 主机侧 CPU1 用 `0x3d000`，其余 `0x3f000`；节点侧不设置（保持 0） | probe | `plx87xx/plx_main.c:941-953` |
| 温度 | **无寄存器**；agent 命令 `SENSORS(1)` | 节点 OS 的 sensors 输出经 csa DMA 回传 | `read_temp` | `vcactrl.cpp:3198-3249`、`vca_csa/vca_csa_sysfs.c:73-75` |
| OS 类型 | bootparam `os_type` | 节点 csa probe 写 `LINUX` | `get_os_type` | `plx87xx/plx_hw_ops_vca_csm.c:189-195`、`plx87xx/plx_hw_ops_vca_csa.c:140-149` |
| GOLD BIOS / 温度跳闸 / 电源键覆盖 | SPAD5 `DATA_LOW` | bit0/1/2 | `plx_lbp_get_rcvy_state` | `plx87xx/plx_lbp.c:1142-1181`、`plx87xx/plx_lbp_ifc.h:263-267` |
| 节点 MAC | SPAD6/5 | 见 §2.6 | `plx_lbp_get_mac_addr` | `plx87xx/plx_lbp.c:1183-1232` |
| BIOS 版本/日期/SGX/GPU/TDP | SPAD5/6（`GET_PARAM`） | 64 位值 | `plx_lbp_get_bios_param` | `plx87xx/plx_lbp.c:1695-1777` |
| 恢复跳线状态 | SPAD5 bit0 | `GOLD_IMAGE` | 同上 | `plx87xx/plx_lbp.c:1170-1175` |
| vcablk 门铃 | bootparam `blockio_ftb_db` | - | - | `plx87xx/plx_boot.c:85` |

> 注：BIOS 参数读取有版本门控：BIOS 日期/版本要求协议 ≥ 1.1，SGX/GPU aperture/TDP 要求 ≥ 1.2；协议为 0.0 时回退到缓存，其它不匹配返回 `LBP_PROTOCOL_VERSION_MISMATCH`；`CPU_MAX_FREQ_NON_TURBO` 还要求当前状态精确为 READY（`plx87xx/plx_lbp.c:1704-1746`）。移植时不要跳过这层判断直接读 SPAD。
>
> 注：`link_state` 走 `plx_link_mmio_read()` = `mmio.va + mmio_link_offset + 0x78`（`plx87xx/plx_device.h:196-200`），主机侧 `mmio_link_offset` 为 `0x3d000`（CPU1）或 `0x3f000`（其它），节点侧为 0（`plx87xx/plx_main.c:941-953`）；而 `plx_check_node_link_state()` 走 `reg_base + 0x78`（`plx87xx/plx_main.c:784`），`reg_base = 0x3E000 - port_id*0x2000 + link_side*0x1000`。两者**不是同一个地址**（主机侧相差 0x1000，节点侧一个是 0x78 绝对偏移）。推测 PLX 在多个窗口镜像了 link 寄存器，但「未确认」；移植时应实测确定唯一可信地址，不要照抄两个偏移。

### 7.2 sysfs 暴露

| 属性 | 位置 | 读写 | 实现 |
|---|---|---|---|
| `state` | 主机 `/sys/class/vca/vcaXY/` | 只读 | `vca_csm/vca_csm_sysfs.c:28-45` |
| `link_state` | 同上 | 只读，`up`/`down` | `vca_csm/vca_csm_sysfs.c:176-193` |
| `link_width` | 同上 | 只读，整数 | `vca_csm/vca_csm_sysfs.c:195-208` |
| `bios_flags` | 同上 | 只读，`rcvy_jumper_*` | `vca_csm/vca_csm_sysfs.c:210-228` |
| `os_type` | 同上 | 只读 | `vca_csm/vca_csm_sysfs.c:47-64` |
| `state`（节点侧） | 节点 `/sys/class/vca/vca/` | **可写**（节点 agent 写状态） | `vca_csa/vca_csa_sysfs.c:189-233` |
| `csa_mem`（节点侧） | 同上 | 读写（agent 通道） | `vca_csa/vca_csa_sysfs.c:49-125` |

### 7.3 用户态状态判定的坑

```cpp
/* vcactrl.cpp:1823-1829 */
std::string get_cpu_state(caller_data d)
{
    if (is_power_off(d) || is_link_up(d))
        return read_cpu_sysfs(d, "state");
    else
        return LINK_DOWN_STATE;   // "link_down"
}
```

即：**link 不通时，无论 SPAD 里是什么，对外一律显示 `link_down`**（除非已经是 `power_off`）。`is_link_up()` 读的是 `link_state`，而 `plx_link_status()` 又要求 link 宽度非 0 且状态 != `VCA_LINK_DOWN`（`vcactrl.cpp:828-831`、`plx87xx/plx_hw.c:919-926`）。Windows 移植若只读 SPAD 会得到与 vcactl 不一致的状态。

---

## 8. Windows 移植注意

### 8.1 IRQL 与执行上下文

| 操作 | 原 Linux 上下文 | Windows 要求 | 原因 |
|---|---|---|---|
| 所有 LBP 命令（handshake / map / boot / flash / set_time / get_mac / clear_error） | 进程上下文，持 `lbp_lock` mutex | **PASSIVE_LEVEL**（系统 worker / IoQueue work item） | 内部 `msleep(1)` 轮询、`copy_from_user`、`dma_alloc_coherent(GFP_KERNEL)`、completion 等待（`plx87xx/plx_lbp.c:149-160`、`:465`、`:514`） |
| GPIO 复位 / 电源键 | vca_mgr ioctl 起 kthread | **PASSIVE_LEVEL** | 24 ms～5208 ms 延时（`plx87xx/plx_hw.c:967-1001`） |
| doorbell 0 回调 | **硬中断**，且持 `plx_intr_lock` 自旋锁 | ISR 只做：读 DBIC 清中断、读 SPAD2、`KeInsertQueueDpc`/`WdfInterruptQueueWorkItemForIsr` | `plx87xx/plx_intr.c:66-93` 在 spinlock 内直接调 handler |
| 置事件 | `complete_all`（硬中断里合法） | 在 **DPC/work item** 里 `KeSetEvent` | Windows 的 `KeSetEvent` 要求 IRQL ≤ DISPATCH_LEVEL，DIRQL ISR 不满足 |
| 读 SPAD / 链接寄存器 | 任意 | ≤ DISPATCH_LEVEL 可读，但建议统一 worker | MMIO 读不阻塞 |

### 8.2 只能轮询的部分

| 等待项 | 为什么不能等中断 | 轮询参数 |
|---|---|---|
| `i7_READY` 变成 READY / DONE / BOOTING / OS_READY | 除握手和 `AFTER_REBOOT` 通知外，BIOS 状态变化**不打铃** | 1 ms 一次，上限 `i7_*_timeout_ms`（`plx87xx/plx_lbp.c:216-244`） |
| 命令被消费（`i7_CMD == 0`） | BIOS 不打铃 | 1 ms，`cmd_timeout`（`plx87xx/plx_lbp.c:253-279`） |
| link Gen3 建立 | 无中断源 | 1 s 一次，60 次（`plx87xx/plx_main.c:808-822`） |
| `csa_finished`（agent 回传） | 节点侧完成时不打铃，只写共享内存 | 100 ms 一次，10 s/20 s（`plx87xx/plx_hw_ops_vca_csm.c:485-488`） |
| 电源键释放 | 无中断 | 1 s 一次，10 s（`vcactrl.cpp:1172-1180`） |

> Windows 注意：`KeDelayExecutionThread` 的 1 ms 请求在实际定时器粒度下可能被拉长到 ~15.6 ms，导致"100 ms 超时"实际变成 ~100+ ms 且抖动。建议用 `KeQueryInterruptTime()` 计算**绝对截止时间**，不要用"循环次数 × 1 ms"。

### 8.3 超时取值建议

| 场景 | 采用值 | 说明 |
|---|---|---|
| 握手等门铃 | **30000 ms** | 用户态配置值；内核默认 1000 ms 是历史遗留，直接用会大量误判（`vca_config_parser.cpp:107`） |
| `MAP_RAMDISK` | 100 ms（用户态）→ 建议 1000 ms | 100 ms 对大镜像/慢 BIOS 偏紧（`vca_config_parser.cpp:108`、`plx87xx/plx_lbp.c:489-491`） |
| 一般命令 | 1000 ms | 用户态覆盖内核 100 ms（`vca_config_parser.cpp:109`） |
| 刷 BIOS 完成 | **≥ 600000 ms** | 源码 300 s 与注释"约 10 分钟"矛盾（`plx87xx/plx_lbp.c:781-783`） |
| 等 link | 60 s | 单轮；`first_boot_mgr` 三轮共约 198 s（`plx87xx/plx_main.c:834-875`） |
| 复位去抖 | 2000 ms | 小于此值的重复复位会被**静默丢弃**（`plx87xx/plx_hw.c:1083-1090`） |
| 电源去抖 | 1500 ms | 期间查询返回"忙"（`plx87xx/plx_hw.c:1148-1153`） |
| agent 命令 | 10 s / renew 20 s | `plx87xx/plx_hw_ops_vca_csm.c:27-28` |

### 8.4 失败后的恢复

| 失败点 | 内核已做的清理 | 移植时必须补的动作 |
|---|---|---|
| 握手超时/状态错 | 写 `E5_READY=NOT_READY`；`i7_READY` 不变 | GPIO 复位 → 等 link（3×2 s）→ 重新握手（用户态 3 轮，`vcactrl.cpp:1377-1392`） |
| `MAP_RAMDISK` 超时 | 返回 `LBP_ALLOC_TIMEOUT`，不改 SPAD | 读 SPAD7 判错 → `CLEAR_ERROR` → 重试或复位（`vcactrl.cpp:1406-1421`） |
| 命令返回 `ANY_ERROR` | 读 SPAD7 记录日志；`handle_plx_lbp_error()` 虽已实现但**全工程无调用者**（死代码），实际不会自动清错 | 必须自行走 `CLEAR_ERROR` 序列（§8.5）；清不掉则复位 |
| 复位期间发起 LBP 命令 | `reset_start` 持有 mutex，命令阻塞 | 保证复位在独立 worker，且上层有超时；不要在同一线程里"复位后立刻握手" |
| probe 失败（节点侧） | 写 `i7_READY = DRV_PROBE_ERROR(0x2080)` | 主机侧状态会显示 `drv_probe_error`，需重新 boot（`plx87xx/plx_main.c:1066-1068`） |
| 用户态被 Ctrl-C | 无（内核无感知） | 命令可能仍在内核执行；Windows 侧需可取消的 IOCTL 并等待 worker 收尾 |

### 8.5 `CLEAR_ERROR` 序列（唯一的标准清错路径）

```c
/* plx87xx/plx_lbp.c:1365-1392 */
plx_write_spad(xdev, PLX_LBP_SPAD_i7_ERROR, PLX_LBP_ERROR_NO_ERROR);   // 先清错误码
err = plx_lbp_wait_for_i7_state(xdev, PLX_LBP_i7_READY, cmd_timeout);   // 等回 READY
if (err < 0) return false;
plx_write_spad(xdev, PLX_LBP_SPAD_i7_CMD, cmd_clear_error.value);      // 再发 CLEAR_ERROR
err = plx_lbp_wait_for_i7_cmd_consumed(xdev, cmd_timeout);              // 等 CMD 归零
```

注意该函数**不加锁**（`plx_lbp_clear_error`），调用者必须已持 `lbp_lock`；现有调用点在 `plx87xx/plx_lbp.c:1573`（`handle_plx_lbp_error`，无调用者）、`:1683`、`:1767`（后两者已在锁内）。移植时不要重复加锁导致自死锁。

### 8.6 已确认的实现缺陷 / 移植陷阱

| # | 问题 | 位置 | 影响与建议 |
|---|---|---|---|
| 1 | `plx_lbp_set_param` 的 `case CMD_TIMEOUT` **缺 `break`**，会穿透设置 MAC 超时 | `plx87xx/plx_lbp.c:954-959` | 单独设置 cmd 超时会顺带改 mac 超时；移植时按参数独立存储 |
| 2 | 握手协议版本不匹配**只打日志**，不返回错误 | `plx87xx/plx_lbp.c:344-353` | 后续 `GET_PARAM` 才可能报 `PROTOCOL_VERSION_MISMATCH`；移植时应显式记录版本并在能力判断中使用 |
| 3 | `CLEAR_SMB_EVENT_LOG` 复用 `CMD_FLASH_BIOS` | `plx87xx/plx_lbp.c:846` | 语义靠 param/上下文区分，移植不要"优化"成独立命令 |
| 4 | `plx_lbp_send_ramdisk` 要求 `i7_READY` **精确等于** `0x2` | `plx87xx/plx_lbp.c:457` | 若节点带 `AFTER_REBOOT` 等附加位会直接被拒；不要改成位测试以外的宽松判断 |
| 5 | 刷 BIOS 的完成等待被 `#if OLD_BIOS` 硬编码为 300 s | `plx87xx/plx_lbp.c:779-786` | 与注释"10 分钟"不符，实测为准 |
| 6 | 复位 2 s 内的重复请求被静默忽略 | `plx87xx/plx_hw.c:1083-1090` | 上层会以为"复位成功"，实际什么都没做 |
| 7 | `lbp_lock` 是函数内 `static` 数组 + `first_call` 懒初始化 | `plx87xx/plx_lbp.c:44-58` | 首次并发调用有竞态；Windows 在 DriverEntry 里显式初始化 |
| 8 | `plx_contexts[card][cpu]` 是全局裸数组 | `plx87xx/plx_main.c:86-87` | 多线程访问需自建锁；Windows 用设备上下文链表替代 |
| 9 | `plx_lbp_interrupt_handler` 在硬中断 + 自旋锁内执行 | `plx87xx/plx_intr.c:73-92` | 移植时 ISR 必须极简，禁止任何可阻塞调用 |
| 10 | `xdev->lbp_resetting` 无锁读取 | `plx87xx/plx_lbp.c:973` | Windows 用 `volatile`/`Interlocked` 语义 |
| 11 | `plx_lbp_boot_ramdisk` 全程持锁，内部 `send_ramdisk` 可能拷贝数百 MB（数秒） | `plx87xx/plx_lbp.c:621-662` | 期间复位会被阻塞、复位期间 boot 也会阻塞；移植时给 boot 操作单独的串行化，并保证可取消 |
| 12 | `plx_lbp_flash` 完成后不 unmap ramdisk | `plx87xx/plx_lbp.c:798-807` | 必须靠复位回收；不要假设可以连续刷两次 |

### 8.7 与 00-architecture 的衔接

`00-architecture.md` 的规划是"LBP 协议放用户态、内核只做资源中介"。按本文结论：

- **可放用户态**：SPAD 读写、状态轮询、镜像分块拷贝、超时/重试状态机（全部是 MMIO + 一块 DMA 缓冲）。
- **必须留内核**：doorbell 0 的 ISR/DPC（用户态拿不到硬中断）、GPIO 脉冲（需精确 ms 级、且不能被打断）、BAR/A-LUT 映射与 DMA 缓冲分配。
- **建议的 IOCTL 切分**：`WAIT_DOORBELL(timeout)`、`RESET_NODE`、`POWER_BUTTON(hold_ms)`、`READ_SPAD(idx)` / `WRITE_SPAD(idx,val)`、`ALLOC_DMA(size)`；把 `plx_lbp.c` 里的轮询与命令序列整体搬到 `vcaengine.exe`。
- **镜像传输**：Linux 用 `copy_from_user` 直接读用户缓冲；Windows 若用 `METHOD_BUFFERED`，内核会为整块数据分配系统缓冲并复制两次，256 MB 镜像不可接受。应改为"用户态缓冲 + MDL/共享节 + 驱动只做 DMA 映射"，或直接由用户态把镜像写进已映射的 BAR 窗口。

---

## 附录 A · 常量速查

| 名称 | 值 | 出处 |
|---|---|---|
| `PLX_SPAD0` | `0xC6C` | `plx87xx/plx_hw.h:60` |
| `PLX_LINK_STATUS_AND_CONTROL_REGISTER` | `0x78` | `plx87xx/plx_hw.h:126` |
| `PLX_DBIS` / `PLX_DBIC` | `0xC4C` / `0xC50` | `plx87xx/plx_hw.h:68-69` |
| `PLX_PORT_ID` | `0xC8C` | `plx87xx/plx_hw.h:61` |
| LBP doorbell | `0` | `plx87xx/plx_lbp_ifc.h:210` |
| GPIO 寄存器 | `0x624` | `plx87xx/plx_hw.c:34` |
| DP 大小 / magic / 协议版本 | 4096 / `0xC0011DEA` / `6` | `common/vca_dev_common.h:268-272` |
| LBP 协议版本 | `1.2 (0x12)` | `plx87xx/plx_lbp.h:24` |
| 复位脉冲 | 24 ms | `plx87xx/plx_hw.c:39` |
| 长按断电 | 5208 ms | `plx87xx/plx_hw.c:37` |
| 短按 | 208 ms | `plx87xx/plx_hw.c:38` |
| 复位去抖 | 2000 ms | `plx87xx/plx_device.h:226` |
| 电源去抖 | 1500 ms | `plx87xx/plx_device.h:229` |
| 等 link | 60 s | `plx87xx/plx_main.c:49` |

## 附录 B · 未确认项

| # | 项 | 说明 |
|---|---|---|
| 1 | BIOS 是否校验启动镜像完整性 | 主机侧无 CRC/签名代码，无法从源码确认 |
| 2 | `MAP_RAMDISK` 的 `BAR23`/`BAR45` 具体映射窗口 | 仅作为 param 传入，主机侧不解释 |
| 3 | `DATA_LOW` 的 DDR 大小单位 | 代码注释写 MB，未见 BIOS 侧定义 |
| 4 | `first_boot_mgr` 长按+短按究竟是"断电再上电"还是"对齐" | 注释与实现不完全一致 |
| 5 | `bios_flags`（GOLD_IMAGE）在任意时刻的可靠性 | 与 CPUID/其它 DATA 复用同一寄存器，只在 UP/READY 时读 |
| 6 | `AFTER_REBOOT` 状态下节点是否一定重打 doorbell 0 | 主机侧只被动等待 |
| 7 | `plx_lbp_get_mac_addr` 读到的 MAC 是否为 0 的判据 | 代码留 `TODO: check if MAC address is 0`（`plx87xx/plx_lbp.c:1225`） |
| 8 | 刷 BIOS 实际耗时 | 注释 10 分钟 vs 代码 5 分钟 |
