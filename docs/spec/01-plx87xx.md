# 01 · PLX87XX 硬件接口规格（KMDF 移植用）

> 适用对象：Intel VCA 2（ValleyVista / MonteVista）宿主侧 `plx87xx` 内核模块。
> 目标：只依据源码与机器 `lspci` 转储，给出可直接照写的寄存器级规格。
> 本文只读源码，未修改任何源文件。

## 0. 证据约定

| 记号 | 实际路径 |
|---|---|
| `plx_hw.h` / `plx_hw.c` | `<repo>\src\modsrc\vca\plx87xx\` 下同名文件 |
| `plx_main.c` / `plx_intr.c` / `plx_alm.c` / `plx_lbp.c` / `plx_device.h` | 同上目录 |
| `plx_dma.h` / `plx_dma.c` / `plx_pci.c` | `<repo>\src\modsrc\vca\plx87xx_dma\` 下同名文件 |
| `plx_lbp_ifc.h` | `<repo>\src\modsrc\vca\plx87xx\plx_lbp_ifc.h` |
| `vca_dev_common.h` / `vca_common.h` | `<repo>\src\modsrc\vca\common\` 下同名文件 |
| `hwguide.txt` | `<repo>\spec\refs\vca2-hardware-user-guide.txt` |

约定：

- 所有寄存器宽度均为 **32 bit**，除非另注。
- `R` 只读，`W` 只写，`RW` 可读写，`W1C` 写 1 清零，`W1S` 写 1 置位。
- “绝对偏移”指相对该 PCI 功能 **BAR0 起始**的字节偏移；“块内偏移”指相对 `reg_base`。
- 行号对应本次读取的源码快照；源码若改动，行号需重新核对。
- 标「未确认」的条目表示源码不足以证明，移植时须实测或向硬件方确认。

---

## 1. 拓扑与 BAR

### 1.1 物理拓扑

```
Host Root Complex
  └─ 82:00.0  PLX 8749 上游口（BAR0 256K）
       ├─ 82:00.2 / 82:00.4  8086:2952 DMA 功能（BAR0 8K）
       └─ 83:08.0 ─ 84:00.0  节点 0（8086:2954，BAR0 256K + BAR2 4G）
          83:09.0 ─ 85:xx    空总线（无 endpoint）
          83:10.0 ─ 86:00.0  节点 1（8086:2955）
          83:11.0 ─ 87:00.0  PEX 8717 上游口（BAR0 256K）
                      ├─ 87:00.1  8086:2952 DMA 功能（BAR0 8K）
                      └─ 88:01.0 ─ 89:00.0  节点 2（8086:2956）
```

依据：`hwguide.txt:1059`（82:00.0）、`:1584/1808/2064/2294`（83:08/09/10/11）、`:2545`（84）、`:2746`（86）、`:2941`（87:00.0）、`:3323`（88:01.0）、`:3555`（89）。`83:09.0` 下游无 endpoint，见 `hwguide.txt:1808-2064` 之间无 85 段。

### 1.2 BAR 资源

| 功能 | BDF | Device ID | BAR | 大小/类型 | 示例地址（本机） | 用途 | 证据 |
|---|---|---|---|---|---|---|---|
| 8749 上游口 | 82:00.0 | 10B5:8749 | BAR0 | 256K，32-bit 非预取 | `c8400000` | PLX 全局/端口寄存器（本驱动不直接绑定） | `hwguide.txt:1059,1074` |
| 主机 DMA 0 | 82:00.2 | 8086:2952（subsys 87d0） | BAR0 | 8K，32-bit 非预取 | `c8442000` | PLX DMA 通道寄存器 | `hwguide.txt:1281,1297` |
| 主机 DMA 1 | 82:00.4 | 8086:2952 | BAR0 | 8K | `c8440000` | 同上 | `hwguide.txt:1430,1451` |
| 节点 0 | 84:00.0 | 8086:2954（subsys 1004） | BAR0 | 256K | `c8300000` | 节点寄存器窗口 | `hwguide.txt:2545,2566` |
| 节点 0 | 84:00.0 | 同上 | BAR2 | 4G，64-bit 预取 | `0x3ff00000000` | NTB 地址孔径 | `hwguide.txt:2568` |
| 节点 1 | 86:00.0 | 8086:2955 | BAR0 / BAR2 | 256K / 4G | `c8200000` / `0x3fe00000000` | 同上 | `hwguide.txt:2746,2762,2764` |
| PEX8717 上游 | 87:00.0 | 10B5:8717 | BAR0 | 256K | `c8100000` | 二级交换寄存器 | `hwguide.txt:2941,2965` |
| PEX DMA | 87:00.1 | 8086:2952 | BAR0 | 8K | `c8140000` | 节点 2 的 DMA 通道 | `hwguide.txt:3172,3190` |
| 节点 2 | 89:00.0 | 8086:2956 | BAR0 / BAR2 | 256K / 4G | `c8000000` / `0x3fd00000000` | 同上 | `hwguide.txt:3555,3571,3573` |

源码中的 BAR 编号定义：

| 宏 | 值 | 含义 | 证据 |
|---|---|---|---|
| `PLX_MMIO_BAR` | 0 | 寄存器 BAR | `plx_hw.h:51` |
| `PLX_APER_BAR` | 2 | NTB 孔径 BAR | `plx_hw.h:52` |

映射方式：BAR0 用 `pci_ioremap_bar()`，BAR2 用 `ioremap_wc()`（写合并），见 `plx_main.c:679-694`。

> 示例地址来自本机，Windows 必须从 PnP 资源列表取 `CmResourceTypeMemory`，禁止硬编码。

### 1.3 驱动绑定关系

| 驱动 | 绑定 ID | 实际 BDF | 证据 |
|---|---|---|---|
| `plx87xx_vca` | 10B5:87A0/87A1/87B0/87B1、8086:2953/2958/2959/295A、8086:2954/2955/2956 | 84:00.0、86:00.0、89:00.0 | `plx_main.c:51-65`；`hwguide.txt:2742,2937,3746` |
| `plx87xx_dma` | 10B5:87D0/87E0、8086:2952 | 82:00.2、82:00.4、87:00.1 | `plx_pci.c:34-39`；`hwguide.txt:1426,1574,3319` |
| `pcieport` | 桥 | 82:00.0、83:xx、87:00.0、88:01.0 | `hwguide.txt:1276,1804,2060,2290,2541,3168,3551` |

关键点：**VCA 驱动不绑定 82:00.0**（其 Device ID 8749 不在 `plx87xx_vca` 的 ID 表中，`plx_main.c:51-65`）。所有 PLX 寄存器都是通过节点端点（84/86/89）的 BAR0 访问的；82:00.0 的 BAR0 由 `pcieport` 占用。

> 「未确认」：82:00.0 与节点端点 BAR0 是否映射同一份 256K 寄存器空间（源码只使用节点端点 BAR0，未做交叉验证）。

### 1.4 地址空间总览

| 区域 | 范围 | 说明 | 证据 |
|---|---|---|---|
| BAR0 | 0x00000–0x3FFFF（256K） | PLX 全局、每端口块、A-LUT、RID LUT、GPIO | `hwguide.txt:2566`；`plx_hw.h:51` |
| BAR2 | 0–4GiB-1 | NTB 孔径；对端通过 A-LUT 映射后访问 | `hwguide.txt:2568`；`plx_hw.c:861-878` |

BAR0 内已确认使用的最大偏移为 `0x3FDB8 + 4 = 0x3FDBC`，小于 256K（`0x40000`），依据 `plx_hw.h:73-80`。

---

## 2. BAR0 寄存器

### 2.1 端口寄存器基址 `reg_base`

`reg_base` 由配置空间寄存器 `PLX_PORT_ID`（偏移 `0xC8C`）决定：

- 该寄存器不是 MMIO，而是 **PCI 配置空间（扩展配置）**，用 `pci_read_config_dword()` 读取；`0xC8C > 0xFF`，属于 PCIe 扩展配置空间。证据：`plx_hw.h:61`、`plx_hw.c:393`。
- `link_side = !!(val & (1<<31))`，`port_id = val & 0x1`。证据：`plx_hw.c:398-399`。
- `reg_base = 0x3E000 - port_id*0x2000 + link_side*0x1000`。证据：`plx_hw.c:330-333`。

| `link_side` | `port_id` | `reg_base` | 典型对象 | 证据 |
|---|---|---|---|---|
| 0 | 0 | `0x3E000` | 主机侧端口 0（CPU0） | `plx_hw.c:330-333` |
| 0 | 1 | `0x3C000` | 主机侧端口 1（CPU1） | 同上 |
| 1 | 0 | `0x3F000` | 链路侧端口 0 | 同上 |
| 1 | 1 | `0x3D000` | 链路侧端口 1 | 同上 |

主机侧读取链路状态时另有硬编码偏移：

- CPU1：`mmio_link_offset = 0x3d000`；
- CPU0/CPU2：`mmio_link_offset = 0x3f000`。
证据：`plx_main.c:952-953`。即 CPU0 与 CPU2 都使用端口 0 的链路侧寄存器块，CPU1 使用端口 1。

### 2.2 全局寄存器（BAR0 绝对偏移）

| 偏移 | 名称 | 宏 | 访问 | 含义 | 证据 |
|---|---|---|---|---|---|
| `0x624` | GPIO | `GPIO_REG` | RW | 复位、电源、BIOS 恢复、SMB ID | `plx_hw.c:34`；`plx_hw.h:93-123` |
| `0xA30` | 虚拟调试开关 | `VIRTUAL_DBG_SW_REG` | RW | 调试用，业务路径未使用 | `plx_hw.c:35` |
| `0x260` | EEPROM 状态/控制 | `PLX_EEP_STATUS_CONTROL` | RW | 存在位 [17:16]、CRC 错误位 19 | `plx_hw.h:183,206-215` |
| `0x264` | EEPROM 缓冲 | `PLX_EEP_BUFFER` | RW | 数据缓冲 | `plx_hw.h:184` |
| `0x26C` | EEPROM 地址字节 | `PLX_EEP_ADDRESS_BYTE` | RW | 地址 | `plx_hw.h:185` |
| `0x270` | EEPROM CRC | `PLX_EEP_CRC` | R | CRC 值 | `plx_hw.h:186`；`plx_hw.c:364` |
| `0x61C` | MV straps | `MV_STRAPS_GPIO` | R | 低 4 bit 板型 straps | `plx_hw.h:217-218` |
| `mmio_link_offset + 0x78` | 链路状态/控制 | `PLX_LINK_STATUS_AND_CONTROL_REGISTER` | R | 宽度 [24:20]，Gen [19:16] | `plx_hw.h:126-131`；`plx_hw.c:904-912` |

链路状态解码：宽度 = `(val & 0x1F00000) >> 20`；Gen = `(val & 0xF0000) >> 16`；只有 Gen==3 才返回宽度，否则视为链路 down。证据：`plx_hw.c:904-912`。

### 2.3 每端口寄存器块（相对 `reg_base`）

每个 `reg_base` 块内有 **两个 0x10 对齐的中断窗口**：窗口 0（`+0x00`）和窗口 1（`+0x10`）。源码规则：

- 链路侧：`intr_reg_base = 0x10`（自己用窗口 1），`peer_intr_reg_base` 保持 0（对端用窗口 0）。
- 主机侧：`peer_intr_reg_base = 0x10`（对端用窗口 1），`intr_reg_base` 保持 0（自己用窗口 0）。

证据：`plx_hw.c:426-430`。因此：

| 侧 | 自己的门铃窗口 | 对端（发送目标）窗口 | 证据 |
|---|---|---|---|
| 主机侧 | `reg_base + 0x00` | `reg_base + 0x10` | `plx_hw.c:426-430,706-735` |
| 链路侧 | `reg_base + 0x10` | `reg_base + 0x00` | 同上 |

> 「未确认」：窗口 0/1 在硬件手册中的正式命名，以及主机、链路两侧读到的同名寄存器是否为同一物理寄存器的镜像。源码只能证明上述使用规则。

窗口内寄存器：

| 窗口内偏移 | 名称 | 宏 | 访问 | 含义 | 证据 |
|---|---|---|---|---|---|
| `+0xC4C` | 门铃置位 | `PLX_DBIS` | W | 写 `1<<n`：写**对端窗口**=发往对端；写**自己窗口**=本地回环 | `plx_hw.h:68`；`plx_hw.c:729-735`；`plx_lbp.c:678-680` |
| `+0xC50` | 门铃状态/应答 | `PLX_DBIC` | R/W1C | 读回当前挂起门铃位；写回同值清除 | `plx_hw.h:69`；`plx_hw.c:743-751` |
| `+0xC54` | 门铃屏蔽置位 | `PLX_DBIMS` | W1S | 写 `0xFFFF` 屏蔽全部 | `plx_hw.h:70`；`plx_hw.c:717-722` |
| `+0xC58` | 门铃屏蔽清除 | `PLX_DBIMC` | W1C | 写 `0xFFFF` 使能全部 | `plx_hw.h:71`；`plx_hw.c:706-711` |
| `+0xC6C` | SPAD0 | `PLX_SPAD0` | RW | 8 个 scratchpad 的起始 | `plx_hw.h:60`；`plx_hw.c:676-700` |
| `+0xC94` | A-LUT 控制 | `PLX_A_LUT_CONTROL` | RW | bit31/bit28 使能；写 0 关闭 | `plx_hw.h:145-146`；`plx_hw.c:75-78` |
| `+0xC3C` | BAR2 地址翻译 | `PLX_BAR2_AT` | RW | 低 32 位 | `plx_hw.h:63` |
| `+0xC40` | BAR3 地址翻译 | `PLX_BAR3_AT` | RW | 高 32 位 | `plx_hw.h:64` |
| `+0xC44` / `+0xC48` | BAR4/5 翻译 | `PLX_BAR4_AT` / `PLX_BAR5_AT` | RW | 本驱动未使用 | `plx_hw.h:65-66` |

`plx_program_bar23_at()` 会写 BAR2/3 翻译寄存器，但全源码无调用点，仅定义于 `plx_hw.c:831-846`。

#### 绝对地址示例（端口 0 主机侧，`reg_base=0x3E000`）

| 寄存器 | 自己窗口（主机） | 对端窗口（链路） |
|---|---|---|
| DBIS | `0x3EC4C`（本地回环，blockio 本地通知） | `0x3EC5C`（主机向链路发门铃） |
| DBIC | `0x3EC50` | — |
| DBIMS | `0x3EC54` | — |
| DBIMC | `0x3EC58` | — |
| SPAD0 | `0x3EC6C` | — |
| A-LUT 控制 | `0x3EC94` | — |

计算依据：`0x3E000 + 0x10 + 0xC4C = 0x3EC5C`；`0x3E000 + 0xC50 = 0x3EC50`。

端口 1 主机侧（`0x3C000`）对应为 `0x3CC50`（DBIC）、`0x3CC5C`（向链路发 DBIS）、`0x3CC94`（A-LUT 控制）。

### 2.4 门铃数量与分配

| 项 | 值 | 证据 |
|---|---|---|
| 门铃总数 | 16 | `plx_hw.h:57-58` |
| 位掩码 | `DB_TO_MASK(n) = 1u << n` | `plx_hw.h:133-134` |
| 门铃 0 | 保留给 LBP | `plx_lbp_ifc.h:210`；`plx_intr.c:375-377` |
| 动态分配 | `(next % 15) + 1`，即 1–15 轮转 | `plx_intr.c:372-379` |
| 中断源上限 | `PLX_NUM_OFFSETS = 32` | `plx_intr.h:28` |

### 2.5 SPAD（scratchpad）寄存器

`SPAD[i]` 绝对偏移 = `reg_base + 0xC6C + 4*i`，共 8 个。证据：`plx_hw.h:60`、`plx_hw.c:680,695`。

| i | 名称（LBP 语义） | 用途 | 证据 |
|---|---|---|---|
| 0 | `PLX_DPLO_SPAD` / `BOOTPARAM_ADDR_LOW` | 设备页物理地址低 32 位 | `plx_hw.h:135`；`plx_lbp_ifc.h:27` |
| 1 | `PLX_DPHI_SPAD` / `BOOTPARAM_ADDR_HIGH` | 设备页物理地址高 32 位 | `plx_hw.h:136`；`plx_lbp_ifc.h:28` |
| 2 | `PLX_HSDB_SPAD` / `i7_READY` | 非生产握手 / 卡侧就绪位图 | `plx_hw.h:137-138`；`plx_lbp_ifc.h:29` |
| 3 | `E5_READY` | 主机侧就绪位图 | `plx_hw.h:139`；`plx_lbp_ifc.h:30` |
| 4 | `i7_CMD` | 命令字（16 bit cmd + 16 bit param） | `plx_lbp_ifc.h:31,173-181` |
| 5 | `DATA_LOW` | 数据低 32 位 | `plx_lbp_ifc.h:32` |
| 6 | `DATA_HIGH` | 数据高 32 位 | `plx_lbp_ifc.h:33` |
| 7 | `i7_ERROR` | UEFI/LBP 错误码 | `plx_lbp_ifc.h:34` |

非生产模式的握手命令编码：`SPAD2 = (0xC0FFEE << 8) | db`。证据：`plx_hw.h:141-143`；`plx_main.c:495-496`。

### 2.6 A-LUT 寄存器

A-LUT 是“地址翻译查找表”，每个端口一张数组，每项由三个 32 位子数组组成。

| 子数组 | 相对项偏移 | 含义 | 证据 |
|---|---|---|---|
| 低 32 位重映射 | `+0x000` | 物理地址 [31:0] | `plx_hw.h:153`；`plx_hw.c:576` |
| 高 32 位重映射 | `+0x400` | 物理地址 [63:32] | `plx_hw.h:154`；`plx_hw.c:572` |
| 权限 | `+0x800` | bit0=写允许，bit1=读允许 | `plx_hw.h:155-157`；`plx_hw.c:580-582` |

数组参数：

| 项 | 值 | 证据 |
|---|---|---|
| 每个子数组项数 | 128 | `plx_hw.h:159` |
| 第二子数组起始 | `+0x1000` | `plx_hw.h:158`；`plx_hw.c:254-258` |
| 项步长 | 4 字节 | `plx_hw.c:257` |
| 单张表最大项数 | 256（2 × 128） | `plx_hw.h:158-159` |
| 使能值 | `0x90000000`（bit31 + bit28） | `plx_hw.h:145-146` |
| 关闭 | 向 `reg_base+0xC94` 写 0 | `plx_hw.c:75-78` |

`a_lut_array_base` 由 `num_ntbs / link_side / port_id` 决定：

| 条件 | `a_lut_array_base` | 证据 |
|---|---|---|
| 2 NTB，主机侧，端口 0 | `0x38000` | `plx_hw.c:458-462` |
| 2 NTB，主机侧，端口 1 | `0x3A000` | 同上 |
| 2 NTB，链路侧，端口 0 | `0x39000` | 同上 |
| 2 NTB，链路侧，端口 1 | `0x3B000` | 同上 |
| 1 NTB，主机侧 | `0x38000` | `plx_hw.c:463-468` |
| 1 NTB，链路侧 | `0x3A000` | 同上 |

`num_ntbs` 判定：2956 / 295A → 1；2954 / 2955 / 2953 / 2958 / 2959 → 2；未知 PLX ID 默认 2。证据：`plx_hw.c:432-456`。

**子数组与 `num_ntbs` 的关系（易错点）**：`segments_num = 256 / num_ntbs`（`plx_alm.c:153`）。

- 2 NTB：每端口 128 段，只用 `+0x0000` 子数组；
- 1 NTB：每端口 256 段，使用 `+0x0000` 和 `+0x1000` 两个子数组。

`+0x1000` 恰好等于相邻数组的基址（如 `0x38000` 的第二子数组在 `0x39000`），但两种配置互斥，因此不会冲突。

A-LUT 项地址：

```
entry = a_lut_array_base
      + (idx >= 128 ? 0x1000 : 0)
      + (idx % 128) * 4
```

低/高/权限分别在 `entry+0x000`、`entry+0x400`、`entry+0x800`。证据：`plx_hw.c:254-258`。

### 2.7 RID LUT

RID LUT 用于把发起者 ID（Requester ID）翻译成主机侧可接受的 BDF。每个 NT 端口有两条表项，第二条专门给 DMA 功能使用。

| 表项 | 端口 0 偏移 | 端口 1 偏移 | 证据 |
|---|---|---|---|
| NT 虚拟侧 | `0x3EDB4` | `0x3CDB4` | `plx_hw.h:73,77` |
| NT 虚拟侧 +4（DMA） | `0x3EDB8` | `0x3CDB8` | `plx_hw.h:74,78` |
| NT 链路侧 | `0x3FDB4` | `0x3DDB4` | `plx_hw.h:75,79` |
| NT 链路侧 +4（DMA） | `0x3FDB8` | `0x3DDB8` | `plx_hw.h:76,80` |

与 `reg_base` 的关系（可验证）：端口 0 主机 `0x3E000+0xDB4=0x3EDB4`；端口 0 链路 `0x3F000+0xDB4=0x3FDB4`；端口 1 主机 `0x3C000+0xDB4=0x3CDB4`；端口 1 链路 `0x3D000+0xDB4=0x3DDB4`。因此可统一记为 **`reg_base + 0xDB4`（NT 用）/ `reg_base + 0xDB8`（DMA 用）**。

使能位：

| 宏 | 值 | 证据 |
|---|---|---|
| `PLX_RID_LUT_ENABLE` | `0x00010001`（bit16 + bit0） | `plx_hw.h:81` |
| `PLX_RID_LUT_ENABLE_1` | `0x1`（仅 bit0） | `plx_hw.h:82` |

### 2.8 EEPROM 与 straps

仅 **主机侧** 在 `plx_hw_init` 中检查 EEPROM；链路侧跳过。证据：`plx_hw.c:420-424`。

| 检查 | 判据 | 失败 | 证据 |
|---|---|---|---|
| 存在性 | `0x260[17:16] == 1` | 返回 `-EIO` | `plx_hw.c:347-362`；`plx_hw.h:207-211` |
| CRC | `0x260[19] == 0` | 返回 `-EIO` | `plx_hw.c:367-370`；`plx_hw.h:213-215` |
| CRC 值 | 从 `0x270` 读出并打印 | 不阻断 | `plx_hw.c:364-365` |

> EEPROM 编程（`plx_update_eeprom`）不在本文范围；移植时若只做运行期驱动，可只做“存在 + CRC 通过”检查。

### 2.9 DMA 功能 BAR0（8K）

DMA 是独立的 PCI 功能（8086:2952 / 10B5:87D0/87E0），BAR0 仅映射 8K。证据：`plx_pci.c:34-39,98`；`hwguide.txt:1297`。

通道基址 `ch_base_addr = 0x200`，所有通道寄存器实际偏移 = `0x200 + 下表偏移`。证据：`plx_dma.c:769`。

| 偏移（通道内） | 绝对偏移 | 名称 | 访问 | 含义 | 证据 |
|---|---|---|---|---|---|
| `0x00` | `0x200` | `BLK_SRC_LOWER` | RW | 块模式源低 32 位 | `plx_dma.h:54` |
| `0x04` | `0x204` | `BLK_SRC_UPPER` | RW | 块模式源高 32 位 | `plx_dma.h:55` |
| `0x08` | `0x208` | `BLK_DST_LOWER` | RW | 块模式目的低 32 位 | `plx_dma.h:56` |
| `0x0C` | `0x20C` | `BLK_DST_UPPER` | RW | 块模式目的高 32 位 | `plx_dma.h:57` |
| `0x10` | `0x210` | `BLK_TRSFR_SIZE` | RW | 块模式传输长度 | `plx_dma.h:58` |
| `0x14` | `0x214` | `DESC_RING_ADDR_LOW` | RW | 描述符环物理地址低 32 位 | `plx_dma.h:59` |
| `0x18` | `0x218` | `DESC_RING_ADDR_HIGH` | RW | 描述符环物理地址高 32 位 | `plx_dma.h:60` |
| `0x1C` | `0x21C` | `NEXT_DESC_ADDR_LOW` | RW | 下一个描述符地址低 32 位 | `plx_dma.h:61` |
| `0x20` | `0x220` | `DESC_RING_SIZE` | RW | 环深度（项数），写 2048 | `plx_dma.h:62` |
| `0x24` | `0x224` | `LAST_DESC_ADDR_LOW` | R | 硬件最后取指描述符地址 | `plx_dma.h:63` |
| `0x28` | `0x228` | `LAST_DESC_XFER_SIZE` | R | 最后描述符传输长度 | `plx_dma.h:64` |
| `0x34` | `0x234` | `MAX_PREFETCH` | RW | 预取上限 | `plx_dma.h:65` |
| `0x38` | `0x238` | `CTRL_STATUS` | RW | 启动/暂停/模式/状态 | `plx_dma.h:66-83` |
| `0x3C` | `0x23C` | `INTR_CTRL_STATUS` | RW | 中断使能与状态 | `plx_dma.h:84-105` |
| `0x58` | `0x258` | `STA_RAM_THRESH` | RW | 统计 RAM 阈值 | `plx_dma.h:106` |
| `0x5C` / `0x60` | `0x25C` / `0x260` | `STA0_HDR/PLD_RAM` | RW | 统计 | `plx_dma.h:107-108` |
| `0xA4` / `0xA8` | `0x2A4` / `0x2A8` | `STA1_HDR/PLD_RAM` | RW | 统计 | `plx_dma.h:109-110` |
| — | `0x1F8` | `GLOBAL_CTL` | RW | 全局控制；源码仅定义未使用 | `plx_dma.h:52` |
| — | `0x90` | `PCI_DEV_CTL2_REG` | RW | 关闭完成超时；通过 MMIO 访问 | `plx_dma.h:112-126`；`plx_dma.c:338` |

> 「未确认」：`0x90` 在源码中名为 “PCIe Device Control 2”，但通过 BAR0 MMIO 写而非配置空间写；该功能是否把配置空间镜像到 BAR0，源码无法证明。移植时优先用配置空间写 Device Control 2（若确有需要）。

---

## 3. 初始化序列

### 3.1 主机侧 probe 主流程

顺序严格按 `plx_probe()`（`plx_main.c:885-1078`）：

| 步 | 动作 | 寄存器/值 | 等待 | 失败判据 | 证据 |
|---|---|---|---|---|---|
| 1 | 由 subsystem ID 判定卡型 | `0x1000/1001/1002/1004` | — | 未知 → `-ENXIO` | `plx_main.c:509-524,899-911` |
| 2 | 使能 PCI、成为 bus master、申请区域、64 位 DMA mask | — | — | 任一步失败则退出 | `plx_main.c:628-649` |
| 3 | 映射 BAR0 / BAR2 | BAR0 noncached；BAR2 WC | — | 映射失败 → `-EIO` | `plx_main.c:679-694` |
| 4 | 读 `PORT_ID`，算 `reg_base` / `reg_base_peer` | 配置 `0xC8C` | — | 配置读失败 | `plx_hw.c:393-401` |
| 5 | 主机侧检查 EEPROM | `0x260`、`0x270` | — | 不存在/CRC 错 → `-EIO` | `plx_hw.c:420-424,342-376` |
| 6 | 按 Device ID 定 `num_ntbs` | 2956/295A→1，其余→2 | — | 无（未知默认 2） | `plx_hw.c:432-456` |
| 7 | 计算 `a_lut_array_base` | 见 2.6 | — | 无 | `plx_hw.c:458-468` |
| 8 | 编程 NT RID LUT | `reg_base+0xDB4` | — | 找不到 root port → `-ENXIO` | `plx_hw.c:207-242,472-476` |
| 9 | 编程 DMA RID LUT | `reg_base+0xDB8` | — | 无 | `plx_hw.c:155-197,477-481` |
| 10 | 关闭 A-LUT、清表、按需使能 | `reg_base+0xC94` | — | 无 | `plx_hw.c:297-311,483-487` |
| 11 | 初始化 A-LUT 管理器 | `segments=256/num_ntbs`、`seg=aper_len/segments` | — | `-ENOMEM` | `plx_alm.c:148-175`；`plx_hw.c:496-504` |
| 12 | 注册 INTx、使能全部门铃 | `DBIMC=0xFFFF` | — | 注册失败 → 退出 | `plx_intr.c:333-361,494-515`；`plx_hw.c:706-711` |
| 13 | 分配 4K 设备页并写 SPAD0/1 | `VCA_DP_SIZE=4096` | — | `-ENOMEM` | `plx_main.c:114-125,138-154,969-976`；`vca_dev_common.h:268` |
| 14 | 申请 DMA 通道 | — | — | DMA 未就绪 → `-EPROBE_DEFER` | `plx_main.c:988-992` |
| 15 | LBP 初始化（生产卡） | `SPAD3 = E5_NOT_READY` | — | 门铃 0 IRQ 注册失败 | `plx_lbp.c:93-137`；`plx_main.c:994-1003` |
| 16 | 首次启动处理 | VV: 复位；MV: GPIO 初始化 + 电源循环线程 | `GPIO_DEF_WAIT_TIME=508ms` | 3 次仍无链路 → `-ETIME` | `plx_main.c:1016-1025,834-875`；`plx_hw.c:1042-1054` |
| 17 | 链路侧：分配 blockio 页、注册设备 | `BLOKIO_DEVPAGE_SIZE=2*PAGE_SIZE` | — | 分配失败 | `plx_main.c:1028-1034,741-758` |

### 3.2 链路侧 probe（对端视角）

链路侧走 `plx_rdp_init()`（`plx_main.c:156-230`）：

| 步 | 动作 | 地址/值 | 失败判据 | 证据 |
|---|---|---|---|---|
| 1 | 从 SPAD0/1 读设备页物理地址 | `SPAD0/1` | `0` 或 `~0` → `-ENODEV` | `plx_main.c:164-172` |
| 2 | 通过 A-LUT 把设备页映射进 BAR2 | `plx_ioremap()` | 映射失败 → `-ENOMEM` | `plx_main.c:174-181`；`plx_hw.c:855-879` |
| 3 | 校验 bootparam magic | `VCA_MAGIC=0xC0011DEA` | 不匹配 → `-EINVAL` | `plx_main.c:191-201`；`vca_dev_common.h:270` |
| 4 | 校验协议版本并回写 | 读 `version_host`，写 `version_card`；`0x6` | 不匹配 → `-EINVAL` | `plx_main.c:203-214`；`vca_dev_common.h:272` |
| 5 | 成功 | 写 `SPAD2 = 1<<13`（`DRV_PROBE_DONE`） | — | `plx_main.c:225-228`；`plx_lbp_ifc.h:54` |
| 6 | 失败 | 写 `SPAD2 = 1<<7`（`GENERAL_ERROR`） | — | `plx_main.c:217-224`；`plx_lbp_ifc.h:47` |

### 3.3 LBP 握手（主机运行期，生产卡）

`plx_lbp_handshake()`（`plx_lbp.c:282-388`）：

| 步 | 动作 | 寄存器/值 | 超时 | 证据 |
|---|---|---|---|---|
| 1 | 清命令 | `SPAD4 = 0` | — | `plx_lbp.c:322` |
| 2 | 宣告“等待握手中断” | `SPAD3 = 0x1`（`E5_WAITING_FOR_IRQ`），并填 CPUID/slot/NT port | — | `plx_lbp.c:300-308,334` |
| 3 | 等卡侧门铃 0 | 门铃 0 IRQ | 1000 ms | `plx_lbp.c:337,35` |
| 4 | 读卡侧就绪字并核对协议版本 | `SPAD2`；期望 1.2 | — | `plx_lbp.c:344-353`；`plx_lbp.h:24` |
| 5 | 读 DDR 容量 | `SPAD5` | — | `plx_lbp.c:356` |
| 6 | 写 CPUID | `SPAD5 = index`，`SPAD6 = 0` | — | `plx_lbp.c:359-360` |
| 7 | 置 `E5_READY` | `SPAD3 = 0x2` | — | `plx_lbp.c:363` |
| 8 | 等卡侧 `i7_READY`（bit1） | `SPAD2 & 0x2` | 1000 ms | `plx_lbp.c:367-370,183-199` |
| 9 | 失败回退 | `SPAD3 = 0` | — | `plx_lbp.c:385` |

### 3.4 时序与失败判据汇总

| 项 | 值 | 证据 |
|---|---|---|
| 链路状态轮询 | 60 次 × 1 s | `plx_main.c:49,808-822` |
| LBP 中断超时 | 1000 ms | `plx_lbp.c:35` |
| LBP 分配超时 | 1000 ms | `plx_lbp.c:36` |
| LBP 命令超时 | 100 ms | `plx_lbp.c:37` |
| LBP MAC 写超时 | 1000 ms | `plx_lbp.c:38` |
| 首次启动电源循环 | 最多 3 次，每次长按 5208 ms + 500 ms + 短按 208 ms | `plx_main.c:834-875`；`plx_hw.c:37-38` |
| 复位脉冲 | 24 ms | `plx_hw.c:39,1109` |
| 复位去抖 | 2000 ms | `plx_device.h:226`；`plx_hw.c:1083-1090` |
| 复位后等待 | 100 ms | `plx_hw.c:1115` |
| 电源去抖 | 1500 ms | `plx_device.h:229`；`plx_hw.c:1149-1153` |
| GPIO 默认值等待 | 508 ms | `plx_hw.c:40,1051` |
| EEPROM 轮询 | 50 µs × 1000 次 | `plx_hw.h:201-202` |
| DMA 暂停轮询 | 5 × 1000 ms | `plx_dma.c:156-163`；`plx_dma.h:38` |

---

## 4. 地址翻译算法

### 4.1 A-LUT 添加映射（伪代码）

```text
add_a_lut(addr, size):
    mask = segment_size - 1
    base = addr & ~mask
    n    = ceil(((addr & mask) + size) / segment_size)
    seg  = alloc_n_consecutive_segments(n)   # 可复用已有大映射中的空洞
    for i in 0..n-1:
        off = a_lut_array_base + entry_offset(seg + i)
        write32(off + 0x400, base >> 32)
        write32(off + 0x000, base & 0xFFFFFFFF)
        wmb()
        write32(off + 0x800, 0x3)            # 读+写允许
        base += segment_size
    mb()
    read32(last_permission)                  # 读回，确认硬件已吸收
    return seg * segment_size + (addr & mask)
```

依据：`plx_hw.c:536-616`；权限位 `plx_hw.h:156-157`；`wmb/mb` 与读回 `plx_hw.c:579-597`。

删除映射只清权限位，不清地址：

```text
del_a_lut(addr):
    seg = addr / segment_size
    (start, n) = release_ref(seg)
    for i in start .. start+n-1:
        write32(a_lut_array_base + entry_offset(i) + 0x800, 0)
```

依据：`plx_hw.c:629-663`；引用计数与延迟释放见 `plx_alm.c:220-250,385-403`。

### 4.2 A-LUT 具体例子

条件：2 NTB、BAR2 孔径 4 GiB、`num_ntbs=2`。

- `segments_num = 256 / 2 = 128`
- `segment_size = 4 GiB / 128 = 32 MiB = 0x2000000`

证据：`plx_alm.c:153-154`。

映射物理地址 `PA = 0x1_2345_6789`：

| 步骤 | 计算 | 结果 |
|---|---|---|
| mask | `0x2000000 - 1` | `0x1FFFFFF` |
| 段内偏移 | `PA & mask` | `0x3456789` |
| 段基址 | `PA & ~mask` | `0x1_2000_0000` |
| 段数 | `ceil((0x3456789 + size)/0x2000000)` | size ≤ 0x1CBA9877 时为 1 |
| 假设分配到段 3 | `3 * 0x2000000 + 0x3456789` | `0x09456789` |

按 A-LUT 的“暴露本侧内存给对端”语义，对端通过其 BAR2 的该偏移访问（若对端 BAR2 基址为 `B`，则 CPU 地址为 `B + 0x09456789`）。返回值为孔径内偏移，不含 BAR2 基址，见 `plx_hw.c:601-602,878`。

> 「未确认」：`plx_device.h:118-127` 的注释说“在本侧数组加表项，让对端访问本侧内存”；但 `plx_ioremap()`（`plx_hw.c:855-879`）在加表项后直接用 **本侧** `aper.va + 偏移` 访问。源码的方向语义存在矛盾，移植时需实测确定（见第 9 节 #13）。

### 4.3 RID LUT 编码

主机/NT 侧（`plx_rid_lut`，`plx_hw.c:126-133`）：

```text
value = (root_port_bus << 24)
      | ((root_port_dev & 0x0F) << 19)
      | (root_complex_bus << 8)
      | ((root_complex_dev & 0x0F) << 3)
      | 0x00010001
```

DMA 侧（`plx_rid_lut_dma`，`plx_hw.c:142-145`）：

```text
value = (dma_bus << 8)
      | ((dma_dev & 0x0F) << 3)
      | 0x1
```

字段表：

| 位域 | 主机/NT 含义 | DMA 含义 | 证据 |
|---|---|---|---|
| `[31:24]` | root port bus | — | `plx_hw.c:130` |
| `[22:19]` | root port device | — | `plx_hw.c:130` |
| `[16]` | 使能（`0x00010000`） | — | `plx_hw.h:81` |
| `[15:8]` | root complex bus | DMA bus | `plx_hw.c:131,144` |
| `[6:3]` | root complex device | DMA device | `plx_hw.c:131,144` |
| `[0]` | 使能 | 使能 | `plx_hw.h:81-82` |

`DMA bus` 的取值：主机侧取 **NT 端口往上两级的总线号**，即 `pdev->bus->parent->parent->number`；链路侧取自己的 `pdev->bus->number`。证据：`plx_hw.c:176-184`。

### 4.4 RID LUT 具体例子

由本机转储：

- 节点 0：`84:00.0`；父总线 `0x83`；祖父总线 `0x82`。
- 主机 DMA 功能位于 `82:00.2` / `82:00.4`，即总线 `0x82`、设备号 0。

因此主机侧 DMA RID LUT：

```text
dma_bus = 0x82, dma_dev = 0
value   = (0x82 << 8) | (0 << 3) | 0x1 = 0x8201
```

写入 `reg_base + 0xDB8`（端口 0 主机侧即 `0x3EDB8`）。依据：`plx_hw.c:186-194`；`plx_hw.h:74,82`。

> 「未确认」：`VCA_DMA_DEVICE` 固定为 0（`plx_hw.h:84`），而实际上 DMA 功能是 `82:00.2` 与 `82:00.4`，其 **function number** 为 2/4。RID LUT 编码只包含 bus 和 device（bits [6:3]），不包含 function，因此硬件可能按“设备号”匹配整个多功能设备。需实测确认。

> 「未确认」：主机/NT 侧 root port 的 BDF 例子依赖具体平台 root port；源码只按“向上找到 `PCI_EXP_TYPE_ROOT_PORT`”计算（`plx_hw.c:88-96,225-235`），未给出固定 BDF。

---

## 5. 中断模型

### 5.1 结论

| 项 | 结论 | 证据 |
|---|---|---|
| 实际使用 | **Legacy INTx，共享** | `plx_intr.c:333-361,494-515` |
| MSI | 代码存在，但被无条件跳过 | `plx_intr.c:284-323,498-502` |
| MSI-X | 源码中未发现任何 MSI-X 调用 | —（负向检索） |
| INTx 使能 | `pci_intx(pdev, 1)` | `plx_intr.c:338` |
| 共享标志 | `IRQF_SHARED` | `plx_intr.c:346` |
| 门铃使能 | 向 `DBIMC` 写 `0xFFFF` | `plx_hw.c:706-711` |
| 门铃屏蔽 | 向 `DBIMS` 写 `0xFFFF` | `plx_hw.c:717-722` |

MSI 被跳过的原因见源码注释：“Disable MSI for now as it is resulting in hangs while running SCIF unit tests.”（`plx_intr.c:498-501`）。这是**硬性设计现状**，Windows 移植若改用 MSI，必须自行验证稳定性。

### 5.2 中断源与门铃方向

| 门铃 | 用途 | 方向 | 证据 |
|---|---|---|---|
| 0 | LBP 握手 | 卡 → 主机（主机注册回调） | `plx_lbp_ifc.h:210`；`plx_lbp.c:123-125` |
| 1–15 | 动态分配（blockio、延迟握手等） | 双向 | `plx_intr.c:372-379`；`plx_main.c:966,484` |

发送：向 **对端窗口** 的 `DBIS` 写 `1<<n`（`plx_hw.c:729-735`）。
本机回环：向 **自己窗口** 的 `DBIS` 写 `1<<n`，会命中自己的 `DBIC`；blockio 用它通知本地后端实例（源码注释 “Send doorbell to local backend instance”）。证据：`plx_lbp.c:678-680`。
接收：读 **自己窗口** 的 `DBIC`，得到挂起位图，再写回同值清除（`plx_hw.c:743-751`）。
屏蔽：`DBIMS` 写 1 屏蔽；`DBIMC` 写 1 使能（`plx_hw.c:706-722`）。

### 5.3 ISR 流程

1. 读 `DBIC`（读即取走当前挂起位），随后写回同值确认清除。证据：`plx_hw.c:743-751`。
2. 若返回 0，返回 `IRQ_NONE`，让共享中断框架继续调用其他设备的 ISR。证据：`plx_intr.c:66-71`。
3. 持 `plx_intr_lock` 自旋锁，对每个置位调用该源上的 `handler`（硬中断上下文）。证据：`plx_intr.c:73-92`。
4. 把对应 bit 记入 `irq_info.mask`，返回 `IRQ_WAKE_THREAD`。证据：`plx_intr.c:90-93`。
5. 线程化部分 `plx_thread_fn` 清 bit 并调用 `thread_fn`。证据：`plx_intr.c:27-49`。

### 5.4 共享中断的注意事项

| 风险 | 说明 | 证据 |
|---|---|---|
| 误判为本设备中断 | 必须读 `DBIC` 且为 0 时返回 `IRQ_NONE` | `plx_intr.c:66-71` |
| 电平触发未及时清除 | 不清 `DBIC` 会持续触发；ISR 必须先 ack | `plx_hw.c:743-751` |
| 同一门铃多个回调 | 源码允许同一源挂多个回调并打印 “Interrupt shared” 警告 | `plx_intr.c:155-168` |
| 硬中断上下文限制 | `handler` 在自旋锁内运行，不能睡眠 | `plx_intr.c:73-92` |
| 回调注销 | 通过 cookie 中的 ID 在 32 个源中查找 | `plx_intr.c:188-217,462-484` |

> Windows 的 INTx 共享与 Linux 语义一致：ISR 必须能安全地“不是我就返回 FALSE”。KMDF 中通过 `WdfInterruptCreate` 的共享配置实现（见第 8 节）。

---

## 6. DMA 引擎

### 6.1 枚举与资源

| 项 | 值 | 证据 |
|---|---|---|
| 独立 PCI 功能 | 8086:2952 / 10B5:87D0 / 10B5:87E0 | `plx_pci.c:34-39` |
| BAR | 仅 BAR0，8K | `plx_pci.c:98`；`hwguide.txt:1297` |
| DMA mask | 64 位（consistent 也是 64 位） | `plx_pci.c:106-110` |
| bus master | `pci_set_master()` | `plx_pci.c:117` |
| 通道数 | 每功能 1 个 | `plx_dma.c:822-823` |
| 通道寄存器基址 | `0x200` | `plx_dma.c:769` |

### 6.2 描述符格式

每个描述符 16 字节，4 个 32 位字。证据：`plx_dma.h:129-134`；`plx_dma.c:102`。

| 字 | 位域 | 含义 | 证据 |
|---|---|---|---|
| `dw0` | `[26:0]` | 传输长度（字节），最大 `0x7FFFFFF` | `plx_dma.h:50`；`plx_dma.c:517` |
| `dw0` | `[27]` | 0=标准描述符，1=扩展描述符 | `plx_dma.h:45-46` |
| `dw0` | `[28]` | 目的链路错误（状态） | `plx_dma.h:44` |
| `dw0` | `[29]` | 源链路错误（状态） | `plx_dma.h:43` |
| `dw0` | `[30]` | 完成时产生中断 | `plx_dma.h:42`；`plx_dma.c:525-526` |
| `dw0` | `[31]` | VALID：1=待处理，硬件完成后写回 0 | `plx_dma.h:41`；`plx_dma.c:271,543-547` |
| `dw1` | `[31:16]` | 源地址 `[47:32]` | `plx_dma.c:518` |
| `dw1` | `[15:0]` | 目的地址 `[47:32]` | `plx_dma.c:518` |
| `dw2` | `[31:0]` | 目的地址 `[31:0]` | `plx_dma.c:519` |
| `dw3` | `[31:0]` | 源地址 `[31:0]` | `plx_dma.c:520` |

地址只有 48 位有效：源/目的的高 16 位（`[47:32]`）分别放在 `dw1` 的高/低半字。

> 「未确认」：`PLX_DESC_EXTD_DESC`（`dw0[27]=1`）的扩展格式源码未实现，注释明确写 “Extended descriptor support required”（`plx_dma.c:506`）。移植时只使用标准描述符。

### 6.3 描述符环

| 项 | 值 | 证据 |
|---|---|---|
| 环深度 | `PLX_DMA_DESC_RX_SIZE = 2048` 项 | `plx_dma.h:33` |
| 单项大小 | 16 字节 | `plx_dma.h:129-134` |
| 环总大小 | 32768 字节 | `plx_dma.c:99` |
| 对齐 | 64 字节（`PLX_DMA_ALIGN_BYTES`） | `plx_dma.h:34-36`；`plx_dma.c:104` |
| 分配方式 | `dma_alloc_coherent`（物理连续、cache 一致） | `plx_dma.c:105` |
| 索引回绕 | `(i+1) & 2047` | `plx_dma.c:75-78` |
| 环基址寄存器 | `+0x14` 低 32 位、`+0x18` 高 32 位 | `plx_dma.c:225-228` |
| 环大小寄存器 | `+0x20 = 2048` | `plx_dma.c:229` |
| 下一个描述符寄存器 | `+0x1C = 环基址低 32 位` | `plx_dma.c:231-232` |

### 6.4 启动 / 停止 / 完成

| 操作 | 步骤 | 证据 |
|---|---|---|
| 使能通道 | 保留 `ctrl[29:13]` 配置；置 `WB_ENABLE(bit2)`；清模式位并置 `OFFCHIP_MODE(bit6:5=2)`；清暂停、置 `PAUSE_DONE_STATUS(bit9)` | `plx_dma.c:170-200` |
| 编程环 | 先清 0 源/目的/长度/环地址/大小/next，再写基址、大小、next | `plx_dma.c:128-140,220-233` |
| 启动 | `CTRL_STATUS \|= HEADER_LOG(bit31) \| STATUS_BITS(bits 8,9,10,12) \| START(bit3)` | `plx_dma.c:235-247`；`plx_dma.h:70,83` |
| 停止 | 置 `PAUSED(bit0)`、清 `START`，轮询 `PAUSE_DONE_STATUS(bit9)`，最多 5 s | `plx_dma.c:142-168` |
| 完成判定 | 硬件把描述符 `dw0[31]` 写回 0；软件从 `last_tail` 走到 `head`，遇 VALID=1 即停止 | `plx_dma.c:249-327` |
| 完成前的读屏障 | 若 VALID 仍为 1，读 `LAST_DESC_ADDR_LOW` 强制一次 PCI 读，再复查 VALID | `plx_dma.c:271-307` |

### 6.5 中断

| 项 | 值 | 证据 |
|---|---|---|
| 每描述符中断 | `dw0[30]=1` | `plx_dma.h:42` |
| 全局使能 | 仅 `ERROR_INTR_EN(bit0)` + `ABORT_DONE_INTR_EN(bit3)` | `plx_dma.c:210-218` |
| 状态位 | ERROR=bit16、INVLD_DESC=bit17、DESC_DONE=bit18、ABORT_DONE=bit19、GRACE_PAUSE=bit20、IMM_PAUSE=bit21 | `plx_dma.h:91-96` |
| 应答 | 读 `+0x3C`，再写回同值 | `plx_dma.c:668-674` |
| 错误处理 | 任一错误位置位 → `dma_hang=true`，只能靠 PLX 复位恢复 | `plx_dma.c:692-698` |
| 硬件 hang 检测 | 使能时若 `CTRL_STATUS[30]`（IN_PROGRESS）仍为 1 → 判定 hang | `plx_dma.c:174-181`；`plx_dma.h:80` |

> 「未确认」：`PLX_DMA_DESC_DONE_INTR_STATUS`（bit18）没有对应的“使能”位；每描述符的 `INTR_ENABLE` 是否足以产生中断，源码未显式说明（中断使能表只列了 error/abort 等）。移植时建议同时轮询 VALID 位，不单纯依赖中断。

### 6.6 地址与对齐要求

| 项 | 要求 | 证据 |
|---|---|---|
| 描述符环 | 物理连续、64 字节对齐、64 位可寻址 | `plx_dma.c:104-110` |
| 描述符环地址 | 低/高 32 位分别写入 | `plx_dma.c:225-228` |
| 数据缓冲区 | 64 字节对齐“建议”；不对齐只告警，不失败 | `plx_dma.c:644-650` |
| 单描述符最大长度 | `(1<<27)-1 = 134217727` 字节 | `plx_dma.h:50`；`plx_dma.c:825` |
| 地址宽度 | 48 位有效 | `plx_dma.c:518-520` |
| 16 MB 边界提示 | `CHECK_DMA_ZONE` 仅打印调试信息 | `vca_common.h:375-379`；`plx_dma.c:110` |

### 6.7 典型提交序列

```text
prep_memcpy(src, dst, len):
    if ring_free < ndesc: start + cleanup; retry
    for each chunk:
        dw1 = (src>>16 & 0xFFFF0000) | (dst>>32)
        dw2 = dst & 0xFFFFFFFF
        dw3 = src & 0xFFFFFFFF
        dw0 = size | (last ? INTR : 0) | VALID
        wmb()                      # 先写 dw1..dw3，再写 dw0
    submit: 若需要 fence，单独置一个 VALID 描述符
    issue_pending: CTRL_STATUS |= START
```

依据：`plx_dma.c:508-541,549-621`。

---

## 7. 复位与上电

### 7.1 GPIO 位定义（寄存器 `0x624`）

| 位 | 名称 | 宏 | 有效电平 | 证据 |
|---|---|---|---|---|
| 0 | M2 复位 | `PLX_M2_RESET_BIT` | 低有效 | `plx_hw.h:116` |
| 1 | VV CPU0 复位 / MV CPU1 复位 | `PLX_VV_CPU0_RESET_BIT` / `PLX_MV_CPU1_RESET_BIT` | 低有效 | `plx_hw.h:93,97` |
| 2 | VV CPU1 复位 / MV CPU0 复位 / 金 BIOS 更新 | `PLX_VV_CPU1_RESET_BIT` / `PLX_MV_CPU0_RESET_BIT` / `PLX_GOLD_BIOS_UPDATE` | 低有效 | `plx_hw.h:94,96,110` |
| 3 | VV CPU2 复位 / MV CPU2 复位 | `PLX_VV_CPU2_RESET_BIT` / `PLX_MV_CPU2_RESET_BIT` | 低有效 | `plx_hw.h:95,98` |
| 4 | SMB ID0 / MV CPU0 BIOS 恢复 | `PLX_SEL0_BIT` / `PLX_BIOS_RCV_MODE_CPU0` | 低有效（恢复） | `plx_hw.h:100,111` |
| 5 | SMB ID1 / MV CPU2 BIOS 恢复 | `PLX_SEL1_BIT` / `PLX_BIOS_RCV_MODE_CPU2` | 低有效（恢复） | `plx_hw.h:101,113` |
| 6 | SMB ID2 / MV CPU1 BIOS 恢复 | `PLX_SEL2_BIT` / `PLX_BIOS_RCV_MODE_CPU1` | 低有效（恢复） | `plx_hw.h:102,112` |
| 7 | 整卡复位 | `PLX_CARD_RESET_BIT` | 低有效 | `plx_hw.h:115` |
| 8 | CPU2 电源按钮 | `PLX_CPU2_POWER_BIT` | 低有效 | `plx_hw.h:108` |
| 9 | CPU0 电源按钮 | `PLX_CPU0_POWER_BIT` | 低有效 | `plx_hw.h:106` |
| 10 | CPU1 电源按钮 | `PLX_CPU1_POWER_BIT` | 低有效 | `plx_hw.h:107` |

默认值 `PLX_MV_DEF_GPIO_VAL` = bit0–bit10 全 1 = `0x7FF`。证据：`plx_hw.h:118-123`。

### 7.2 电平语义

`signal_bit()` 的实现是“拉低 → 等待 → 复查仍为低 → 拉高”：

| 阶段 | 动作 | 证据 |
|---|---|---|
| 断言 | 读 `GPIO`，`data &= ~bit`，写回 | `plx_hw.c:975-977` |
| 等待 | 按 `ms` 睡眠 | `plx_hw.c:983-987` |
| 复查 | 读回；若 bit 仍为 1，打印 “UNEXPECTED RESET SIGNAL” | `plx_hw.c:992-1000` |
| 释放 | `data \|= bit`，写回 | `plx_hw.c:994-995` |

因此 **0 = 断言（复位/按下），1 = 释放（正常运行）**。所有 GPIO 操作在 `mmio_lock` 互斥锁内完成（`plx_hw.c:974-978,989-996`）。

### 7.3 整卡/单节点复位时序

`plx_card_reset()`（`plx_hw.c:1062-1119`）：

| 步 | 动作 | 时间 | 失败/忽略条件 | 证据 |
|---|---|---|---|---|
| 1 | 校验 `cpu_id`，取 `plx_contexts[card][cpu]` | — | 越界或无上下文 → 返回 | `plx_hw.c:1069-1079` |
| 2 | 去抖检查 | 距上次 < 2000 ms → 忽略 | 打印并返回 | `plx_hw.c:1081-1090` |
| 3 | 记录时间戳 | — | — | `plx_hw.c:1091` |
| 4 | 按卡型选位表 | — | 非 VV/MV → 返回 | `plx_hw.c:1094-1104` |
| 5 | LBP 互锁 | — | — | `plx_hw.c:1108`；`plx_lbp.c:60-67` |
| 6 | 拉低复位位并保持 | 24 ms | 复查失败仅打印 | `plx_hw.c:1109`；`plx_hw.c:39` |
| 7 | 更新时间戳 | — | — | `plx_hw.c:1111-1113` |
| 8 | 等待 | 100 ms | — | `plx_hw.c:1115` |
| 9 | 解除互锁，写 `SPAD2 = 0`（i7_DOWN） | — | — | `plx_hw.c:1116`；`plx_lbp.c:69-80` |

### 7.4 上电/断电（仅 MV）

| 操作 | 保持时间 | 去抖 | 证据 |
|---|---|---|---|
| 长按（强制断电） | 5200 + 8 = 5208 ms | — | `plx_hw.c:37,1191` |
| 短按（切换） | 200 + 8 = 208 ms | — | `plx_hw.c:38,1193` |
| 状态查询 | — | 距上次 1500 ms 内返回“2” | `plx_hw.c:1149-1153`；`plx_device.h:229` |

电源按钮状态：`GPIO` 对应位为 **0** 表示按下（`plx_hw.c:1144-1146`）。VV 卡不支持电源按钮，查询/操作会返回错误（`plx_hw.c:1155-1160,1199-1206`）。

### 7.5 BIOS 恢复模式（仅 MV）

| 操作 | 动作 | 证据 |
|---|---|---|
| 进入恢复 | **清** 对应位（0 = 恢复） | `plx_hw.c:1215-1221` |
| 退出恢复 | **置** 对应位 | `plx_hw.c:1220-1221` |
| CPU0/1/2 位 | 4 / 6 / 5 | `plx_hw.h:111-113` |

### 7.6 首次上电 GPIO 初始化（MV）

若 `GPIO[7]`（`CARD_RESET`）为 0，则写 `0x7FF` 并等待 508 ms。证据：`plx_hw.c:1042-1054`。

> 语义上这是“检测到整卡处于复位态 → 一次性建立所有默认输出”。只在第一次（所有节点共用）执行。

### 7.7 与 LBP 的互锁

| 函数 | 动作 | 证据 |
|---|---|---|
| `plx_lbp_reset_start(card, cpu)` | 获取该 (card,cpu) 的互斥锁；置 `lbp_resetting = true` | `plx_lbp.c:60-67` |
| `plx_lbp_reset_stop(card, cpu)` | 写 `SPAD2 = i7_DOWN(0)`；清 `lbp_resetting`；释放锁 | `plx_lbp.c:69-80` |

含义：复位期间 LBP 协议命令必须等待；复位结束后卡侧就绪状态被强制清零。移植时用一把每节点互斥量实现同样语义。

### 7.8 VV 与 MV 的差异

| 项 | VV | MV | 证据 |
|---|---|---|---|
| 复位位 CPU0/1/2 | 1/2/3 | 2/1/3 | `plx_hw.h:93-98` |
| 上电按钮 | 不支持 | 支持 | `plx_hw.c:1132,1155-1160` |
| 首次启动 | 直接 `plx_card_reset()` | GPIO 初始化 + 电源循环线程 | `plx_main.c:1017-1025` |
| BIOS 恢复 | 不支持 | 支持 | `plx_hw.c:1222-1224,1237-1239` |
| SMB ID | 支持 | 未实现 | `plx_hw.c:1284-1299` |

---

## 8. Windows（KMDF）移植注意

### 8.1 IRQL 约束

| 操作 | 允许 IRQL | 说明 | 依据 |
|---|---|---|---|
| `EvtDriverDeviceAdd` / `EvtDevicePrepareHardware` / `EvtDeviceReleaseHardware` | PASSIVE | 标准 KMDF 回调 | WDK |
| `WdfDeviceMapIoSpace` / `WdfDeviceUnmapIoSpace` | PASSIVE | 映射/取消映射 | WDK |
| `MmMapIoSpaceEx` | PASSIVE（建议） | 大块 4G 映射尤其如此 | WDK |
| `WdfCommonBufferCreate` | PASSIVE | 物理连续内存 | WDK |
| `WdfInterruptCreate` | PASSIVE | 注册中断 | WDK |
| 读取配置空间 `0xC8C` | PASSIVE | 可能阻塞的配置访问 | 建议 |
| `READ_REGISTER_ULONG` / `WRITE_REGISTER_ULONG` | ≤ DISPATCH | 非分页 MMIO | WDK |
| `KeMemoryBarrier` | 任意 | 编译/CPU 屏障 | WDK |
| `KeStallExecutionProcessor` | 任意 | 忙等，单次建议 ≤ 100 µs | WDK |
| `KeDelayExecutionThread` | PASSIVE | 毫秒级等待 | WDK |
| `WdfWaitLockAcquire` | PASSIVE | GPIO/LBP 互斥 | WDK |
| `WdfSpinLockAcquire` | ≤ DISPATCH | 中断与提交路径 | WDK |

**必须放在 PASSIVE 的源码操作**：GPIO 复位/电源（`msleep`/`wait_for_completion`，`plx_hw.c:983-987`）、LBP 握手（`mutex_lock` + 1000 ms 等待，`plx_lbp.c:310,337`）、EEPROM 检查、A-LUT 的大段循环、DMA 暂停轮询（`mdelay(1000)`，`plx_dma.c:162`）。

### 8.2 BAR 映射 API

| 需求 | Linux 源码 | Windows 对应 |
|---|---|---|
| 映射 BAR0 | `pci_ioremap_bar(pdev, 0)` | `WdfDeviceMapIoSpace(dev, pa, len, MmNonCached, &mem)` 或 `MmMapIoSpaceEx(pa, len, PAGE_READWRITE|PAGE_NOCACHE)` |
| 映射 BAR2 | `ioremap_wc(pa, len)` | `MmMapIoSpaceEx(pa, len, PAGE_READWRITE|PAGE_WRITE_COMBINE)` |
| 读写 | `ioread32/iowrite32` | `READ_REGISTER_ULONG/WRITE_REGISTER_ULONG` |
| 取消映射 | `iounmap` | `WdfDeviceUnmapIoSpace`（与 `WdfDeviceMapIoSpace` 配对）或 `MmUnmapIoSpace` |

`WdfDeviceMapIoSpace` 的坑：

1. **参数是物理地址 + 长度，不是 BAR 号**。必须从 `EvtDevicePrepareHardware` 的 `CmResourceTypeMemory` 列表取，不能硬编码 `0x3E000` 之类。
2. 返回 `WDFMEMORY`，其缓冲区即映射后的 VA；必须保存句柄，在 `EvtDeviceReleaseHardware` 中 `WdfDeviceUnmapIoSpace`。
3. **缓存类型不可后改**。寄存器 BAR 用 `MmNonCached`；只有 BAR2 这类预取孔径才可用 `MmWriteCombined`。
4. 映射长度必须是完整 BAR（BAR0 = 0x40000），即使只用到 `0x3FDB8`。
5. `MmMapIoSpaceEx` 要求物理区间确实由 PnP 分配给该设备；对任意 PA 调用会失败或蓝屏。
6. 32 位进程/32 位 OS 无法把 4 GiB 孔径映射进用户态；MVP 建议只在核内映射，按需拷贝或分窗映射。
7. 映射所得 VA 不得用于 DMA 描述符内存；描述符必须来自 `WdfCommonBuffer`（cache 一致）。

### 8.3 不可缓存的寄存器

以下寄存器每次都必须真实读写，禁止用软件影子值代替：

| 寄存器 | 原因 | 证据 |
|---|---|---|
| `DBIC` (`+0xC50`) | 读即取走门铃状态 | `plx_hw.c:743-751` |
| `DBIS` (`+0xC4C`) | 写即发中断 | `plx_hw.c:729-735` |
| `DBIMS` / `DBIMC` | W1S/W1C 语义 | `plx_hw.c:706-722` |
| `SPAD0..7` | 对端/BIOS 并发写 | `plx_lbp_ifc.h:26-36` |
| A-LUT 数组 | 硬件异步消费；权限写后需读回 | `plx_hw.c:572-597` |
| RID LUT | 硬件立即使用 | `plx_hw.c:186-194` |
| `GPIO` (`0x624`) | 读-改-写，且与其他逻辑共享 | `plx_hw.c:974-996` |
| `CTRL_STATUS` / `INTR_CTRL_STATUS` | 状态位实时变化，W1C | `plx_dma.h:66-105` |
| 描述符 `dw0[31]` | 硬件写回 | `plx_dma.c:271,543-547` |
| 链路状态 `0x78` | 实时链路状态 | `plx_hw.c:904-912` |
| EEPROM 状态/CRC | 实时 | `plx_hw.c:347,364` |

### 8.4 内存屏障

| 场景 | 源码做法 | Windows 做法 |
|---|---|---|
| A-LUT 写高/低后、写权限前 | `wmb()` | `KeMemoryBarrier()` 后 `WRITE_REGISTER_ULONG` |
| A-LUT 最后一项权限写后 | `mb()` + 读回最后权限寄存器 | `KeMemoryBarrier()` + `READ_REGISTER_ULONG` 读回 |
| DMA 描述符 dw1–dw3 后、写 dw0 前 | `wmb()` | `KeMemoryBarrier()` 后写 dw0 |
| DMA 写 dw0 后 | 再 `wmb()` | `KeMemoryBarrier()` 后写 doorbell/START |
| 门铃发送前 | 源码未显式加屏障 | 建议 `KeMemoryBarrier()` 后写 `DBIS`，再读回一个寄存器冲刷 posted write |
| 描述符完成判断 | 读 `LAST_DESC_ADDR_LOW` 强制 PCI 读，再复查 VALID | 同样：`READ_REGISTER_ULONG` 读 DMA 寄存器，再读描述符 |

注意：x86 上 `WRITE_REGISTER_ULONG` 通常是强序的，但 ARM64 上并非如此；不要把 x86 的行为当成契约。

### 8.5 共享 INTx 的 KMDF 实现

| 项 | 建议 |
|---|---|
| 创建 | `WDF_INTERRUPT_CONFIG_INIT`，设置 `EvtInterruptIsr`、`EvtInterruptDpc`（或 `PassiveHandling=TRUE`），`SharedInterrupt=TRUE` |
| ISR | 只做 `READ_REGISTER_ULONG(DBIC)` → `WRITE_REGISTER_ULONG(DBIC, val)`；`val==0` 返回 `FALSE` |
| 分发 | 在 DPC 或被动级工作项中调用门铃回调；回调可能睡眠（LBP 等待） |
| 使能/禁用 | `EvtInterruptEnable` 里写 `DBIMC=0xFFFF`；`EvtInterruptDisable` 里写 `DBIMS=0xFFFF` |
| 保留 | 门铃 0 给 LBP；动态门铃从 1 开始 |
| MSI | 源码明确禁用 MSI（`plx_intr.c:498-502`）；Windows 首版按 INTx 实现 |

### 8.6 DMA 的 KMDF 实现

| 项 | 建议 |
|---|---|
| 设备对象 | DMA 功能是独立 PDO；在同一驱动中匹配 `8086:2952` / `10B5:87D0/87E0`，或建子设备 |
| 描述符环 | `WdfCommonBufferCreate(32768)`；`WdfCommonBufferGetAlignedLogicalAddress` 取物理地址 |
| 对齐 | `WdfCommonBufferCreateWithConfig` 指定 64 字节对齐（若默认不满足） |
| 编程 | 写 `+0x214`/`+0x218` 基址，`+0x220=2048`，`+0x21C=低 32 位` |
| 数据缓冲 | MVP 用 `WdfCommonBuffer`；不要用 BAR2 映射内存当 DMA 缓冲 |
| 完成 | 轮询描述符 `dw0[31]`；中断只作加速；错误位则标记设备失效 |
| RID LUT | 用 DMA 功能实际 bus/device 计算 `(bus<<8)|(dev<<3)|1`，写入端点 `reg_base+0xDB8` |
| 中断 | DMA 功能自己的 INTx/MSI；源码先试 MSI，失败回退 INTx（`plx_dma.c:725-745`） |

### 8.7 扩展配置空间

`PLX_PORT_ID` 在偏移 `0xC8C`，**超出标准 256 字节配置空间**。Windows 读取方式：

- `WdfFdoQueryForInterface(&GUID_PCI_BUS_INTERFACE_STANDARD2)` 获取 `GetBusData`；
- `GetBusData(Context, PCI_WHICHSPACE_CONFIG, &val, 0xC8C, sizeof(val))`；
- 或发送 `IRP_MN_READ_CONFIG`（PCIe 设备支持扩展配置）。

不要用只支持 `0x00–0xFF` 的旧接口。

### 8.8 枚举与电源

| 项 | 建议 |
|---|---|
| 多功能 | 82:00.0/2/4 是同一插槽的多功能设备，Windows 会生成多个 PDO；不要假设只有一个 |
| 桥 | 82:00.0、83:xx、87:00.0、88:01.0 由 `pci.sys`/`pcieport` 管理，驱动不应绑定 |
| 节点 | 84/86/89 是三个独立 PDO；用 `card_id/cpu_id` 关联 |
| 电源 | 设备常开；复位/上电通过 GPIO，不通过 D3；不建议实现 `EvtDeviceD0Exit` 断电 |
| 并发 | 每个节点一把 `WdfWaitLock` 保护 GPIO/LBP；门铃发送可用 `WdfSpinLock` |

### 8.9 其他坑

| 坑 | 说明 | 证据 |
|---|---|---|
| A-LUT 初始化顺序 | `_plx_a_lut_enable()` 在 `plx_alm_init()` 之前调用，清表循环时 `segments_num=0`，硬件旧表项未被清除 | `plx_hw.c:483,496`；`plx_alm.c:153` |
| 两个 A-LUT 宏同时定义 | `VCA_ALUT_CARD_SIDE` 与 `VCA_ALUT_HOST_SIDE` 都定义，导致两侧 `a_lut` 与 `a_lut_peer` 都为真 | `plx_hw.h:54-55`；`plx_hw.c:403-418` |
| A-LUT 使能条件 | 只有 `a_lut_peer` 为真才写 `0x90000000` | `plx_hw.c:304-306` |
| 端口偏移硬编码 | 主机侧链路状态偏移按 CPU 号硬编码 `0x3d000/0x3f000` | `plx_main.c:952-953` |
| RID LUT 硬编码 | 偏移按 NT0/NT1 与侧别硬编码，未用 `reg_base` 计算 | `plx_hw.c:162-170,215-223` |
| DMA 设备号 | `VCA_DMA_DEVICE=0`，忽略 function number | `plx_hw.h:84`；见 4.4 未确认 |
| 忙等 | DMA 暂停轮询用 `mdelay(1000)`，会占用 CPU 1 秒 | `plx_dma.c:162` |
| 中断共享 | INTx 是电平触发，必须读 `DBIC` 确认 | `plx_intr.c:66-71` |

---

## 9. 未确认清单

| # | 事项 | 现状 | 影响 |
|---|---|---|---|
| 1 | 每个 `reg_base` 块内 `+0x00`/`+0x10` 两个中断窗口的硬件正式命名与别名关系 | 源码只能证明主机用窗口 0、链路用窗口 1 | 影响寄存器表命名，不影响读写 |
| 2 | `VCA_ALUT_CARD_SIDE` 与 `VCA_ALUT_HOST_SIDE` 同时定义的设计意图 | 两侧 `a_lut`/`a_lut_peer` 均为真 | 可能导致双向使能；移植时需决定只保留一侧 |
| 3 | A-LUT 初始化顺序缺陷是否在真实硬件上造成残留项 | 清表时 `segments_num=0` | Windows 移植应在 `plx_alm_init` 之后显式清表 |
| 4 | 主机/NT 侧 RID LUT 的 root port BDF 取值 | 源码动态查找，无固定例子 | 需在目标机实测 |
| 5 | DMA RID LUT 的 device 字段是否应包含 function number | 固定 `VCA_DMA_DEVICE=0` | 若 DMA 不通，优先检查此处 |
| 6 | `BAR0+0x90` 是否真是 PCIe Device Control 2 的 MMIO 镜像 | 源码按 MMIO 写 | 移植时优先走配置空间 |
| 7 | `PLX_DMA_DESC_DONE_INTR_STATUS` 的产生条件 | 无对应全局使能位 | 完成判定应同时轮询 VALID |
| 8 | `PLX_DMA_GLOBAL_CTL(0x1F8)` 的用途 | 仅定义，未使用 | 可不实现 |
| 9 | `plx_program_bar23_at()` 是否需要调用 | 全源码无调用 | 若 BAR2 地址翻译未生效，需检查 |
| 10 | 4 GiB BAR2 在 32 位 Windows 的映射上限 | 源码用 `ioremap_wc` 全量映射 | 32 位移植需分窗 |
| 11 | 82:00.0 与节点端点 BAR0 是否映射同一寄存器空间 | 驱动只用节点端点 BAR0 | 影响调试时从哪个 BDF 读写寄存器 |
| 12 | MV 的 `GPIO[7]` 初始值是否总为 0 | 源码以此判断“首次初始化” | 若 EEPROM 已置 1，则跳过默认值写入 |
| 13 | A-LUT 的方向语义 | 注释说“给对端访问本侧”，`plx_ioremap` 却用本侧孔径访问 | 决定表项写在哪一侧、偏移给谁用 |

---

## 附录 A · 宏索引（按主题）

| 宏 | 值 | 主题 | 证据 |
|---|---|---|---|
| `PLX_MMIO_BAR` | 0 | BAR | `plx_hw.h:51` |
| `PLX_APER_BAR` | 2 | BAR | `plx_hw.h:52` |
| `PLX_DOORBELL_IDX_START` | 0 | 门铃 | `plx_hw.h:57` |
| `PLX_NUM_DOORBELL` | 16 | 门铃 | `plx_hw.h:58` |
| `PLX_SPAD0` | `0xC6C` | SPAD | `plx_hw.h:60` |
| `PLX_PORT_ID` | `0xC8C` | 配置空间 | `plx_hw.h:61` |
| `PLX_BAR2_AT` | `0xC3C` | 地址翻译 | `plx_hw.h:63` |
| `PLX_BAR3_AT` | `0xC40` | 地址翻译 | `plx_hw.h:64` |
| `PLX_DBIS` | `0xC4C` | 门铃 | `plx_hw.h:68` |
| `PLX_DBIC` | `0xC50` | 门铃 | `plx_hw.h:69` |
| `PLX_DBIMS` | `0xC54` | 门铃 | `plx_hw.h:70` |
| `PLX_DBIMC` | `0xC58` | 门铃 | `plx_hw.h:71` |
| `PLX_A_LUT_CONTROL` | `0xC94` | A-LUT | `plx_hw.h:145` |
| `PLX_A_LUT_ENABLE` | `0x90000000` | A-LUT | `plx_hw.h:146` |
| `PLX_A_LUT_MAX_ARRAY` | 128 | A-LUT | `plx_hw.h:159` |
| `PLX_A_LUT_ARRAY_OFFSET` | `0x1000` | A-LUT | `plx_hw.h:158` |
| `PLX_LINK_STATUS_AND_CONTROL_REGISTER` | `0x78` | 链路 | `plx_hw.h:126` |
| `PLX_LINK_WIDTH_BITMASK` | `0x1F00000` | 链路 | `plx_hw.h:127` |
| `PLX_LINK_GEN_BITMASK` | `0xF0000` | 链路 | `plx_hw.h:129` |
| `PLX_LINK_GEN3_VALUE` | 3 | 链路 | `plx_hw.h:131` |
| `PLX_MAXDB` | 16 | 门铃 | `plx_hw.h:133` |
| `DB_TO_MASK(n)` | `1u<<n` | 门铃 | `plx_hw.h:134` |
| `PLX_HSDB_CMD` | `0xC0FFEE` | 握手 | `plx_hw.h:141` |
| `PLX_EEP_STATUS_CONTROL` | `0x260` | EEPROM | `plx_hw.h:183` |
| `MV_STRAPS_GPIO` | `0x61C` | straps | `plx_hw.h:217` |
| `VCA_DP_SIZE` | 4096 | 设备页 | `vca_dev_common.h:268` |
| `VCA_MAGIC` | `0xC0011DEA` | 协议 | `vca_dev_common.h:270` |
| `VCA_PROTOCOL_VERSION` | `0x6` | 协议 | `vca_dev_common.h:272` |
| `PLX_DMA_DESC_RX_SIZE` | 2048 | DMA | `plx_dma.h:33` |
| `PLX_DMA_ALIGN_SHIFT` | 6（64 B） | DMA | `plx_dma.h:34` |
| `PLX_DESC_VALID` | `1<<31` | DMA | `plx_dma.h:41` |
| `PLX_DESC_INTR_ENABLE` | `1<<30` | DMA | `plx_dma.h:42` |
| `PLX_DESC_SIZE_MASK` | `(1<<27)-1` | DMA | `plx_dma.h:50` |
| `PLX_DMA_CTRL_STATUS` | `0x38` | DMA | `plx_dma.h:66` |
| `PLX_DMA_CTRL_START` | `1<<3` | DMA | `plx_dma.h:70` |
| `PLX_DMA_INTR_CTRL_STATUS` | `0x3C` | DMA | `plx_dma.h:84` |
| `PLX_DMA_GLOBAL_CTL` | `0x1F8` | DMA | `plx_dma.h:52` |
| `PLX_DMA_PAUSE_TO` | 5 | DMA | `plx_dma.h:38` |

---

### 附：移植最小可用集

若只做“能枚举、能发门铃、能跑 DMA”的 MVP，按以下顺序实现即可：

1. 绑定节点端点（2954/2955/2956），映射 BAR0/BAR2。
2. 读扩展配置 `0xC8C`，算 `reg_base`。
3. 映射中断：INTx 共享 + `DBIMC=0xFFFF`。
4. 实现门铃收发：`DBIS` / `DBIC` / `DBIMS` / `DBIMC`。
5. 绑定 DMA 功能（2952），分配 32 KB `WdfCommonBuffer` 描述符环，按第 6 节编程。
6. 如对端需要访问主机内存，再实现 A-LUT（第 4 节）。
7. GPIO 复位/上电最后做，且严格放 PASSIVE（第 7 节）。
