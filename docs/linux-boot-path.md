# VCA2 Linux 启动路径拆解（Windows 移植的参考实现）

来源：`src/modsrc/vca/plx87xx/`。本文把两侧的初始化顺序、寄存器坐标和失败语义
逐条落到代码行，作为 Windows 驱动的对照基准。

## 1. 两侧的身份判定

`plx_hw_init()` (`plx_hw.c:379-400`) 从 config `0xC8C` 读 `PLX_PORT_ID`：

```c
xdev->link_side = !!(val & (1 << 31));
xdev->port_id   = val & 0x1;
xdev->reg_base       = _plx_get_reg_base(xdev->link_side,  xdev->port_id);
xdev->reg_base_peer  = _plx_get_reg_base(!xdev->link_side, xdev->port_id);
```

```c
static u32 _plx_get_reg_base(u32 link_side, u32 port_id)
{
    return 0x3E000 - port_id * 0x2000 + link_side * 0x1000;
}
```

`link_side=0` 是 **host**（x86 侧），`link_side=1` 是 **node**（Xeon 节点侧）。

## 2. RID LUT（NTB 的门禁）

`plx_program_rid_lut()` (`plx_hw.c:207-242`) 与 `plx_program_rid_lut_dma()`
(`plx_hw.c:155-198`)。**两侧写的是不同的寄存器**：

| 侧 | port | NT 偏移 | DMA 偏移 |
|---|---|---|---|
| host (`link_side=0`) | 0 | `0x3edb4` | `0x3edb8` |
| host | 1 | `0x3cdb4` | `0x3cdb8` |
| node (`link_side=1`) | 0 | `0x3fdb4` | `0x3fdb8` |
| node | 1 | `0x3ddb4` | `0x3ddb8` |

编码（`plx_hw.c:126-145`）：

```c
plx_rid_lut(bus, dev, complex_bus, complex_dev)
  = (bus<<24) | ((dev&0xf)<<19) | (complex_bus<<8) | ((complex_dev&0xf)<<3) | 0x00010001
plx_rid_lut_dma(dma_bus, dma_dev)
  = (dma_bus<<8) | ((dma_dev&0xf)<<3) | 0x00010001
```

`root_complex_bus` 的定义是**一路向上遍历到 PCI 根总线**
（`plx_find_root_complex_bus_num`, `plx_hw.c:105-114`）。所以两侧各自算自己的值，
互不相同也互不干扰。

## 3. A-LUT（跨侧 DRAM 窗口）

### 3.1 使能

`plx_hw.h:54-55` **无条件同时定义** `VCA_ALUT_CARD_SIDE` 和 `VCA_ALUT_HOST_SIDE`，
于是 `plx_hw.c:405-418` 的两段 `#ifdef` 都生效：

| link_side | `a_lut` | `a_lut_peer` |
|---|---|---|
| 0 (host) | **true** | **true** |
| 1 (node) | **true** | **true** |

即**每一侧都拥有自己的表，也都能使能对端的表**。

`_plx_a_lut_enable()` (`plx_hw.c:294-311`) 在 `plx_hw_init` 末尾执行：

```c
plx_a_lut_disable(xdev);                              // 写 0 到 reg_base + 0xC94
plx_a_lut_clear(xdev, xdev->a_lut_array_base);        // 清空自己的数组
if (xdev->a_lut)
    plx_mmio_write(&xdev->mmio, PLX_A_LUT_ENABLE, xdev->reg_base + PLX_A_LUT_CONTROL);
```

`PLX_A_LUT_ENABLE = (1<<28 | 1<<31) = 0x90000000`，`PLX_A_LUT_CONTROL = 0xC94`。

绝对地址：

| 侧 | 自己的控制寄存器 | 对端控制寄存器 |
|---|---|---|
| host port1 | `0x3C000+0xC94 = 0x3CC94` | `0x3D000+0xC94 = 0x3DC94` |
| node port1 | `0x3D000+0xC94 = 0x3DC94` | `0x3C000+0xC94 = 0x3CC94` |

**注意两者互为镜像。** host 写 `0x3DC94` 等于写 node 自己的控制寄存器；
node 启动时 `_plx_a_lut_enable` 会先把它清零再重新使能。

### 3.2 对端使能

`plx_a_lut_peer_enable()` (`plx_hw.c:320-328`) 写 `reg_base_peer + 0xC94`。
调用点只有两处，都在 `plx_lbp.c`（`:454`、`:695`），且都在 `if (xdev->a_lut)` 内。
`plx_lbp_boot_blkdisk()` 在发 `BOOT_BLOCK_IO` **之前**调它（`plx_lbp.c:695-697`）。

### 3.3 数组布局

`plx_hw.c:458-469`：

```c
if (!link_side) a_lut_array_base = port_id ? 0x3a000 : 0x38000;
else            a_lut_array_base = port_id ? 0x3b000 : 0x39000;
```

条目偏移（`plx_get_a_lut_entry_offset`, `plx_hw.c:253-258`）：

```c
array_offset = (idx >= 128) ? 0x1000 : 0;
offset = array_base + array_offset + (idx % 128) * 4;
```

一个条目占三个并行子数组：

| 偏移 | 内容 |
|---|---|
| `+0x000` | 目标地址低 32 位 |
| `+0x400` | 目标地址高 32 位 |
| `+0x800` | 权限（读 `0x2` \| 写 `0x1` = `0x3`） |

段大小（`plx_alm.c:148-160`）：

```c
segments_num = 256 / num_ntbs;              // 2 个 NTB -> 128
segment_size = aper_len / segments_num;     // 1 GiB / 128 = 8 MiB
```

写入顺序（`plx_add_a_lut_entry`, `plx_hw.c:562-590`）：先 lower，再 upper，
`wmb()`，最后 permission。**最后写 permission 是因为硬件在那时才锁存整个条目。**

## 4. DP（bootparam 设备页）

### 4.1 host 发布

`plx_dp_init()` (`plx_main.c:114-125`) 用 `dma_zalloc_coherent` 分配 4096 字节，
`plx_bootparam_init()` 填 `magic = 0xC0011DEA`、`version_host = 6`，
`plx_dp_notify()` 把**自己的物理地址**写进 SPAD[0]/[1]：

```c
plx_set_dp_addr(xdev, dp_addr);      // plx_hw.c:1807-1813
  plx_write_spad(xdev, PLX_DPLO_SPAD /* 0 */, dp_addr);
  plx_write_spad(xdev, PLX_DPHI_SPAD /* 1 */, dp_addr >> 32);
```

### 4.2 node 读取

`plx_rdp_init()` (`plx_main.c:157-230`)：

```c
dp_dma_addr = plx_get_dp_addr(xdev);                  // SPAD[0] | SPAD[1]<<32
if (dp_dma_addr == 0 || dp_dma_addr == ~0ULL) { err = -ENODEV; goto skip_rdp; }

xdev->rdp = plx_ioremap(xdev, dp_dma_addr, VCA_DP_SIZE);   // 关键：走 A-LUT 翻译
if (!xdev->rdp) { err = -ENOMEM; goto skip_rdp; }

bootparam = xdev->rdp;
magic = ioread32(&bootparam->magic);
if (VCA_MAGIC != magic) { err = -EINVAL; goto skip_rdp; }   // <-- 只有过了这里

version = ioread32(&bootparam->version_host);
iowrite32(VCA_PROTOCOL_VERSION /* 6 */, &bootparam->version_card);   // 才写 version_card
```

`plx_ioremap()` (`plx_hw.c:855-878`) 是 node 能读 host DP 的**唯一途径**：
`a_lut` 为 true 时先 `plx_add_a_lut_entry()` 把 host 物理地址映射进自己的 aperture，
返回 `aper.va + 翻译后偏移`。

## 5. 失败语义（重要）

`plx_rdp_init` 的出口 (`plx_main.c:213-229`)：

```c
skip_rdp:
    if (err) { xdev->hs_done = false;  plx_write_spad(..., i7_READY, GENERAL_ERROR /* 0x80 */); }
    else     { xdev->hs_done = true;   plx_write_spad(..., i7_READY, DRV_PROBE_DONE /* 0x2000 */); }
```

`probe` 的错误标签是**级联 fallthrough**（`plx_main.c:1057-1072`）：

```
blockio_dev_page_dealloc → lbp_deinit → dma_remove → cleanup_debug_dir
    → free_interrupts → unmap_resources → deinit_pci_device → destroy_plx_device
```

```c
unmap_resources:
    if ((xdev->link_side) && (rc != -EPROBE_DEFER))
        plx_write_spad(xdev, PLX_LBP_SPAD_i7_READY, PLX_LBP_i7_DRV_PROBE_ERROR);
```

`PLX_LBP_i7_DRV_PROBE_ERROR = DRV_PROBE_DONE | GENERAL_ERROR = 0x2080`
(`plx_lbp_ifc.h:54-55`)。

**结论：`SPAD[2] == 0x2080` 只能说明「probe 走到了最后一级错误处理」，
不能定位是哪一步失败**——`rdp_init` 自身失败和它之后的任何一步失败，
最终都写成同一个值。

唯一能区分的是 `version_card`：

- 读到 **0** → `plx_rdp_init` 里 magic 校验**没有通过**（写 `version_card` 在它之后）。
- 读到 **6** → magic 通过，节点成功读到了 host 的 bootparam。

## 6. Windows 侧对照

| 项目 | Linux | Windows 现状 |
|---|---|---|
| RID LUT host port1 | `0x3cdb4` / `0x3cdb8` | ✅ 已实现（`0x3DB4`，值为 `0xae010001`） |
| A-LUT 条目编码 | lower/upper/perm，`+0/0x400/0x800` | ✅ `Alut.c` 一致 |
| A-LUT 段大小 | `aper_len / 128` | ⚠️ 代码一致，但 IOCTL 读回 `segment 0`（待查） |
| aperture 映射 | `ioremap_wc`（write-combined） | ⚠️ 用 `MmNonCached` |
| DP 发布 | 写 SPAD[0]/[1] | ✅ `Device.c:74-78` |
| DP 读取 | `plx_ioremap` 走 A-LUT | ❌ 无对应实现 |
| `version_card` | 节点写 | 只读不写（本来就不该 host 写） |
| MAP_BAR 到用户态 | N/A | ⚠️ `VcawfMapPages` 对 MMIO 误用 `MmBuildMdlForNonPagedPool` |

### 待验证的假设

`0x3CC94`（host 自己的 A-LUT 控制）与 `0x3DC94`（node 自己的）互为镜像。
host 侧工具（`vca_regw`、`vcablkd`）一直在写 `0x3DC94`，而按 Linux 语义
那是 **node 的表**。`plx_lbp_boot_blkdisk` 确实这么做（`plx_a_lut_peer_enable`），
所以 BIOS 阶段没问题；但节点内核启动后 `_plx_a_lut_enable` 会
**先 disable 再 clear 再 enable**，把 host 写进去的状态冲掉。

如果节点在这之后没能自己重建 host DP 需要的条目，node→host 就会失败，
而 `version_card` 停在 0 正是这个签名。
