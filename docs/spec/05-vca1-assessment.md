# 05 · VCA1 利用价值评估

> 结论先行：**不建议采购，也不建议为它投入移植工作。** 只有在免费或极低价、
> 且要拍「两代同驱」时才有话题价值。
>
> **2026-11-16 补记（实测推翻两处判断）**：
> 1. 第 3 节第 4 条「无 recover-BIOS」**错误**。VCA1 有恢复镜像，且固件通过
>    `SPAD[5]` bit0 (`PLX_GOLD_IMAGE`) 主动上报是否运行在金镜像上
>    （`plx_lbp_ifc.h:263-267`、`plx_lbp.c:1142-1181`）。只是主机侧
>    `plx_turn_rcv_mode()` 对 VV 是空实现（`plx_hw.c:1215-1225`），所以
>    `vca_goldboot.exe` 对 VCA1 无效——能力存在，驱动没接。
> 2. 第 4 节「投入产出不成立」在**手头已有卡**的前提下已不适用。实测三节点
>    均可完成 LBP 握手（`SPAD[2]=0x04000002`）、读出连续真实 MAC
>    （`aa:bb:cc:dd:ee:xx/57/58`）、BAR2 孔径可读（非全 FF）。两代同驱不只是
>    「有话题价值」，是已经跑通的路径。

## 1. 硬件事实

| 项目 | VCA1（VCA1283LVV） | VCA2（VCA1585LMV） |
|---|---|---|
| 节点数 | 3 | 3 |
| CPU | Xeon E3-1283L v4（Broadwell，4C/8T，2.9 GHz，47 W） | Xeon E3-1585L v5（Skylake，4C/8T，45 W） |
| 集显 | Iris Pro P6300（GT3e，128 MB eDRAM） | Iris Pro P580 |
| 内存 | DDR3L 1.35 V ECC SODIMM，32 GB/CPU，整卡 96 GB | DDR4 ECC SODIMM，64 GB/CPU，整卡 192 GB |
| 链路 | PCIe 3.0 x16，**4 lane/节点** | PCIe 3.0 x16，8 lane/节点 |
| 功耗 | 235 W | 235 W |
| 形态 | 全长全高双宽 | 全长全高双宽 |
| 发布/停产 | Q4'15 / 2018-05-24 最后发货 | 2016 / 2020 EOL |

来源：Intel ARK <https://www.intel.com/content/www/us/en/products/sku/87380/intel-visual-compute-accelerator-vca1283lvv/specifications.html>；
硬件指南 <https://www.colfax-intl.com/downloads/vca_spechw_users_guide_r1_1.pdf>；
PCN <https://cdrdv2-public.intel.com/811880/PCN116046-01.pdf>。

## 2. 代号与源码支持

- **VV = ValleyVista = VCA1；MV = MonteVista = VCA2**。
  枚举 `src/modsrc/vca/common/vca_common.h:39-48`；`plx87xx/plx_main.c:906-910` 同时打印两代名称；
  型号后缀 `VCA1283LVV` / `VCA1585LMV` 互证。
- Subsystem ID 区分代际：`0x1001`/`0x1002` = VV，`0x1004` = MV（`plx_main.c:509-520`）。
- 两代复位 GPIO 位不同：`plx87xx/plx_hw.c:44-52`；LBP 初始化两代都走（`plx_main.c:994-1008`），
  LBP 只要求 `VCA_PRODUCTION`、并非 MV 专属（`plx_lbp.c:970/1049/1147`）。
- GEN1 特例硬编码在用户态：无电源键（`apps_src/src/vcactrl.cpp:1243-1245`）、无 SGX
  （`3670/3779`）、仅 MV 校验 BIOS 2.0（`2238`）。

**但**：VCASS 2.3 的官方节点支持矩阵只列 VCA2，VCA1 是 2.2 时代的支持项
（`spec/refs/vca-software-user-guide.txt` Table 5/6）。代码没删，验证已停。

## 3. 为什么是减分项

1. **不便宜**：国内 VCA2 整卡约 400 元（闲鱼，3× E3-1585L v5 + 48 GB ECC）；
   VCA1 可查报价约 $350（拆机、缺挡板），折合约 2500 元。
2. **官方不再验证**：2.3 矩阵移除 VCA1，BIOS 2018 年冻结，LBP 版本兼容性未确认。
3. **硬件全面落后**：每节点 PCIe lane 减半、DDR3L 上限 96 GB、Broadwell/P6300，
   功耗却同样是 235 W。
4. **功能更少**：无 SGX、无 TDP 控制、aperture ≤ 1024、无电源键、无 recover-BIOS。
   —— 其中「无 recover-BIOS」**已于 2026-11-16 证伪**，见文首补记：VCA1 有金镜像
   与恢复跳线，固件会上报 `PLX_GOLD_IMAGE`，缺的只是驱动侧 `plx_turn_rcv_mode()`
   的 VV 分支。

## 4. 唯一可能的价值

- 驱动层几乎零成本兼容：`VcaHw.h` 已经有 `VCA_CARD_VV/MV` 与两套复位位，
  `CardType` 走 IOCTL 下发即可。若手头已有卡，值得顺手验证「一套驱动点亮两代」。
- 单独为它买卡、为它调试 BIOS/LBP，投入产出不成立。

### 4.1 实测状态（2026-11-16）

VCA1 已推进到与 VCA2 同等阶段，无驱动改动，只用现有 `C:\vca_p2` 工具链：

| 阶段 | 结果 |
|---|---|
| 三节点枚举 | 2954/2955/2956，subsys `0x1002` 全部 OK |
| LBP 握手 | 三节点 `SPAD[2] = 0x04000002`（READY） |
| 节点 MAC | `aa:bb:cc:dd:ee:xx` / `:57` / `:58`，连续真实值 |
| RID LUT | 三节点按拓扑写出（root port bus `0xAE`；node0/1 DMA `0xAF`、node2 `0xB3`） |
| BAR2 孔径 | `0xf000eef3` / `0xf000e2c3`，**非全 FF**（VCA2 当时是全 FF） |

两个必须先修的坑（均已在工具/脚本层定位）：

1. **`vca_lbphand.c:335` 写死 slot/port = 0**，而 `SPAD[3]` 是
   `ready\|CPUID\|pci_slot_id\|ntb_port_id` 四字段联合体，驱动填的是真实值
   （`plx_lbp.c:303-308`）。不补真实 slot，节点永不回 READY。
   正确值：node0 `0x00080002`、node1 `0x01090002`、node2 `0x00080002`。
2. **`vca_goldboot.exe` 对 VCA1 是空操作**（`plx_hw.c:1215-1225`），要动恢复
   跳线只能直接写 GPIO `0x624`。

另：三节点之所以长期被判「固件从未运行」，实为一根碰撞短接的跳线；分离后即恢复。
参见 memory `vca1-jumper-short-fake-death`。

## 5. 二手信息

| 卡 | 价格 | 来源 |
|---|---|---|
| VCA1 | $349.95（拆机，缺挡板，48 GB DDR3） | techyparts |
| VCA2 | 约 400 元（整卡，48 GB ECC） | 闲鱼 / 知乎 2025 |

闲鱼未检索到 VCA1；eBay 有在售但成交价未确认。
