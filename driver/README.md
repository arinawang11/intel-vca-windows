# vcawf.sys — 构建与安装

## 当前状态

**Debug x64 已编译通过（0 错误）**，并已用 WDK 自动生成的测试证书完成
sys + cat 签名。包目录：

```
bin\x64\Debug\vcawf\
  vcawf.sys
  vcawf.inf
  vcawf.cat
```

## 前置

| 组件 | 版本 | 当前 |
|---|---|---|
| Visual Studio 2022 BuildTools | 17.14 | 已装 |
| Windows SDK | 10.0.26100 | 已装 |
| WDK | 10.0.26100 (25H2) | 已装 |
| VS 组件 `Component.Microsoft.Windows.DriverKit.BuildTools` | 17.14 | 已装 |

注意：WDK 28000/26H1 面向 VS 2026，**不能**用于 VS 2022；必须装 26100。
仅装 WDK 主包不够，还要装上面的 VS 组件，否则
`WindowsKernelModeDriver10.0` 平台工具集不存在，工程报 MSB4019。

本工程已规避的两个环境问题：未安装 VC Spectre 缓解库，故显式设
`SpectreMitigation=false`；x64 的 WDK props 不提供 `FileDigestAlgorithm`
默认值，故显式设 `sha256`。

## 构建

```bat
cd <repo>\driver
build.cmd Debug
```

产物在 `bin\x64\Debug\vcawf\`（sys + inf + cat），`bin\x64\Debug\` 下另有
`vcawf.cer` 和 pdb。

工程说明：WDK 单项目构建默认只把 INF 放进打包目录，`.sys` 不会自动跟进，
导致 inf2cat 报 "vcawf.sys ... is missing"。`vcawf.vcxproj` 里的
`VcawfAddBinaryToPackage` target 把链接产物加入 `FilesToPackage` 解决。

## 测试签名

WDK 已按 `SignMode=TestSign` 自动签名 sys 和 cat，证书是
`bin\x64\Debug\vcawf.cer`。安装前需把该证书导入受信任的发布者：

```powershell
Import-Certificate -FilePath <repo>\driver\bin\x64\Debug\vcawf.cer `
  -CertStoreLocation Cert:\LocalMachine\TrustedPublisher
```

开发机还需要：

```bat
bcdedit /set testsigning on
bcdedit /set nointegritychecks on
```

并在 BIOS 关闭 Secure Boot，然后重启。

## 安装

管理员 PowerShell：

```powershell
pnputil /add-driver <repo>\driver\bin\x64\Debug\vcawf\vcawf.inf /install
```

或用 `devcon` 只绑某个功能：

```bat
devcon install vcawf.inf "PCI\VEN_8086&DEV_2953"
```

卸载：

```powershell
pnputil /delete-driver oemXX.inf /uninstall /force
```

## P1 验收

```bat
cd <repo>\user
build.cmd
vcawf_probe.exe
```

### 2026-11-07 实测结果（S2600WF，Server 2025，两台机器共插两张卡）

**机器上是两张卡：一张 VCA1、一张 VCA2。** 早期记录把第二张卡的下游缺失当成
链路故障，那个结论是错的，根因见下面 "INF 绑定桥的严重错误"。

驱动绑定 13 个功能，全部 `problem=0`。实测拓扑：

| 卡 | 上游 | 下游端口 | 节点端点 | SUBSYS | 卡型 |
|---|---|---|---|---|---|
| A | bus 24 `10B5:8733` | 25（4× `8733`）、28/29（`8713`） | 26 / 27 / 30 | `0x1002` | VCA1 (VV) |
| B | bus 175 `10B5:8749` | 176（4× `8749`）、180/181（`8717`） | 177 / 179 / 182 | `0x1004` | VCA2 (MV) |

两个必须记住的事实：

1. **卡型由节点端点的子系统 ID 决定**，`0x1002` → VCA1，`0x1004` → VCA2，与
   Linux `plx_card_get_type()` 一致。同一台机器上两种卡可以共存。
2. **`BAR0+0x624` 只在 CPU0/CPU1 节点端点上解码。** 两张卡的 node2 都读
   `0x00000000`（连同 `0x620/0x628/0x62c` 全 0，是未解码而非值为 0）。node2 经
   二级交换机 `8713` 挂接；这与 Linux 对 node2 取 `num_ntbs=1` 是同一件事。
   **交换机上游（8733/8749）不解码 GPIO 块**，读 0 属正常。

因此 `IOCTL_VCA_RESET_NODE`、`IOCTL_VCA_POWER_BUTTON`、`IOCTL_VCA_INIT_GPIO`
三者统一要求 `Role == VcaRoleNodeEndpoint && NodeIndex == 0`，与 Linux
`plx_contexts[card][0]` 的用法一致——`plx_identify_cpu_id()` 只把 `0x2954` 映到 0，
其余返回 -1，所以 `plx_contexts[card][0]` 必然是 node0 端点，不会是交换机上游。

GPIO 读数：VCA1 node0/node1 读 `0x00000FFF`，VCA2 写默认值后读 `0x000007FF`。
两者的 `CARD_RESET`（bit 7）都为 1，即复位线已释放，节点没有压在复位里。

### INF 绑定桥的严重错误（2026-11-07 修复）

**症状**：卡 B 的三个节点端点从不出现；PnP 库里只有 `Unknown`/`present=False`
残影。早期误判为"卡内链路断开"和"EEPROM 未烧录"，都被实测推翻（EEPROM
签名 OK、CRC 无错，`0x260 = 0x00810000`）。

**根因**：`vcawf.inf` 把 `10B5:8749` / `8717` / `87A0..B1` 绑给了本驱动。
这些都**不是 PCIe 端点，而是 PCI-to-PCI 桥**：

- `vca2-hardware-user-guide.txt:1059` 把上游口 dump 成 `PCI bridge ... 8749`，
  `:1584` 把下游口同样 dump 成 `PCI bridge ... 8749`
- Windows 自己也这么认：`DEVPKEY_PciDevice_DeviceType = 9`（`PciDeviceTypeBridge`），
  两张卡的上游一致

一旦功能驱动接管桥，Windows 就不再把它当桥用，**不转发配置周期，整棵下游子树
静默消失**。实测证据：修复前 `8749` 的 `svc=vcawf`、`Children` 为空；卡 A 的
`8733` 因为不在 INF 里、仍由 `pci.sys` 管，`Children` 有 4 个端口。

**修复**：从 INF 移除全部桥功能，只保留真正的端点：

```inf
%DeviceName%=VcaWf_Install, PCI\VEN_10B5&DEV_87D0   ; DMA
%DeviceName%=VcaWf_Install, PCI\VEN_10B5&DEV_87E0   ; DMA
```

**修复后**：`8749` 回到 `svc=pci`，`Children` 立刻出现 4 个下游端口，卡 B 三个
节点在 bus 177/179/182 全部枚举成功，`prob=0`。

**升级注意**：DriverStore 里堆积的旧包都含 `8749` 绑定，删掉一个 8749 就落到
下一个旧版本（实测依次经历 `oem54→oem53→oem52→oem51→oem50`）。必须逐个
`pnputil /delete-driver <oem>.inf /uninstall` 清干净，最后只剩新包，8749 才会
回落到 `pci.inf`。删包时若设备正占用会挂起，先 `pnputil /disable-device <实例ID>`
再删。

`SPEC/01-plx87xx.md:79` 早就写明 Linux **不绑定** `82:00.0`（8749），其 BAR0
由 `pcieport` 占用——我们的 INF 违反了这条。

## P2 状态（GPIO 复位，代码完成，2026-11-07 完成首次实机读数验证）

实机验证范围：三个 IOCTL 的门禁、GPIO 读取、`IOCTL_VCA_INIT_GPIO` 的真机行为。
**尚未**执行复位脉冲本身（会在节点上断电重启，需显式确认后单独做）。

`IOCTL_VCA_INIT_GPIO` 在两张卡上的行为**不同，且都正确**：

- VCA1 (bus 26) node0 → `ERROR_NOT_SUPPORTED`。Gen1 的 EEPROM 已预置 GPIO 默认值
  （实测读回 `0x00000FFF`），Linux 也只在 `VCA_MV` 分支调用 `plx_init_vca_g2_gpios()`
  （`plx_main.c:1022`）。
- VCA2 (bus 177) node0 → 成功写入。实测 `before 0x00000000 → after 0x000007ff`，
  `written=1 waited=1`。`VCA_PLX_MV_DEF_GPIO_VAL` = `0x7FF` 与之吻合。

注意 `vcawf_probe.exe` 会**真的调用** `IOCTL_VCA_INIT_GPIO`（P2 验收的一部分），
在 VCA2 上会写硬件。第二次运行时因为 `CARD_RESET` 位已置位，`written=0 waited=0`，
不会重复写——这个幂等判断来自 `Reset.c:100`（`(before & CARD_RESET_BIT) == 0`）。

`Reset.c` 已与 Linux `plx_hw.c` 逐项对齐：

| 行为 | 常量/实现 | Linux 依据 |
|---|---|---|
| 复位脉冲 24 ms | `VCA_RESET_PULSE_MS` = 16 + 8 | `RESET_PULSE_TIME`，`plx_hw.c:1109` |
| 复位后稳定 100 ms | `VCA_RESET_SETTLE_MS` | `plx_hw.c:1115` |
| 2000 ms 去抖 | `LastResetTick[]`，早于脉冲设置、脉冲后再刷新 | `RESET_GRACE_PERIOD_MS`，`plx_hw.c:1083-1092/1111-1113` |
| VV/MV 位映射 | `VcaResetBitFromNode` 查表 | `plx_reset_bits[2][3]`，`plx_hw.c:42-53` |
| 电源短按 208 ms / 强制关机 5208 ms | `VCA_POWER_OFF_PULSE_MS` / `VCA_POWER_OFF_HOLD_MS` | `POWER_OFF_PULSE_TIME` / `POWER_OFF_HOLD_TIME`，`plx_hw.c:1190-1194` |
| 电源键仅 MV 卡 | `IOCTL_VCA_POWER_BUTTON` 检查 `Ctx->CardType == VCA_CARD_MV` | `plx_hw.c:1177/1199-1207` |

与 Linux 的三处差异是有意为之：

1. `VcawfPulseGpio` 用 `GpioLock` 串行化**整个**脉冲（Linux 只锁两次 RMW），
   避免两个节点并发读-改-写丢位；释放后回读该位，若仍为低则 `DbgPrint` 告警
   （对应 `signal_bit` 的 `UNEXPECTED RESET SIGNAL`）。
2. `HoldMs` 只接受 0 或 ≥5000，其余返回 `STATUS_INVALID_PARAMETER`——硬件只区分
   这两种按压，不再静默取整。
3. `plx_card_reset` 在脉冲前后调用 `plx_lbp_reset_start/stop` 复位 LBP 通道；
   这一步属于 P3，驱动侧尚未接入，等 LBP 实现时补在
   `VcawfResetNode` 的脉冲前后。

## 设计约束

- **VT-d / Kernel DMA Protection 开发期关闭**。Windows 没有 `pci_add_dma_alias`，
  PLX 的 DMA alias 无法声明；开着 IOMMU 时 `ALLOC_DMA` 的逻辑地址可能不可用。
- BAR0 按 `MmMapIoSpaceEx(..., PAGE_NOCACHE)` 映射；用户态拿到 `MmNonCached` 视图。
  BAR2 是 aperture，用户态按 `MmWriteCombined` 映射。
- BAR 顺序假设：翻译资源里第一个 memory 描述符是 BAR0，第二个是 BAR2。BAR1 是
  I/O 空间所以不会混进来。到货后用 `vcawf_probe` 打印的 `BAR0/BAR2 物理地址`核对；
  若不符，改为按 config space 的 BAR 寄存器逐个匹配。
- `MmBuildMdlForNonPagedPool` + `MmMapLockedPagesSpecifyCache(UserMode)` 用于把
  MMIO/DMA 内存映射给用户态。Driver Verifier 的 MDL 检查可能报错，调试时先关掉
  该检查项。
- 中断按**共享 INTx** 实现（源码 `plx_intr.c:498-502` 无条件跳过 MSI）；ISR 读
  `reg_base + IntrRegBase + 0xC50`（DBIC）并回写清位，读到 0 必须返回 FALSE。
  `IntrRegBase` 在链路侧是 `0x10`，主机侧是 `0`；发往对端的门铃用另一个窗口。

## 文件

| 文件 | 内容 |
|---|---|
| `Public.h` | IOCTL 编号与 ABI 结构体，用户态共用 |
| `VcaHw.h` | 从 Linux 源码抄来的寄存器/位/时序常量，逐条标注出处 |
| `Driver.c` | DriverEntry、设备/文件对象、默认队列 |
| `Device.c` | 资源解析、BAR 映射、config space 身份、DMA enabler |
| `Interrupt.c` | DBIC 中断 ack + DPC 唤醒用户态 |
| `Ioctl.c` | 10 个 IOCTL 的实现 |
| `Reset.c` | GPIO 低有效脉冲、复位去抖、电源键 |
| `vcawf.inf` | 绑定 13 个 PCI 功能（含 `2952` DMA 与 `10B5:8749/8717` 交换端口） |
| `vcawf.vcxproj` | WDK 工程 |

## 许可

GPL-2.0-only。`VcaHw.h` 的常量来自 Intel VCA Software Stack（GPL-2.0）。
