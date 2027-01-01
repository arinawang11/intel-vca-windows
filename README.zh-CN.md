# intel-vca-windows

[English](README.md) | **简体中文**

给 Intel VCA1 / VCA2 写的 Windows x64 KMDF 内核驱动（`vcawf.sys`）和用户态 C 协议引擎（VirtIO、`vcablk`、Wintun），顺带整理了单元测试和在 Windows Server 2025 上一步步点亮卡的排障记录。

如果只是想把 VCA 卡稳定挂在宿主机上长期干活，直接用隔壁的 Linux 移植版 [arinawang11/intel-vca-linux](https://github.com/arinawang11/intel-vca-linux) 更省心。这个仓库偏向 Windows 驱动开发和协议折腾，目前已经把 VCA2 的 `vcablk` 启动和 Wintun 网络打通了。

## 怎么拆的

Intel 原版 Linux 驱动把 18 个模块全塞进了内核。写 Windows 版的时候我反着来，把驱动削得越薄越好，能挪到用户态的全放用户态：

- **KMDF 内核驱动（`driver/` -> `vcawf.sys`，KMDF 1.15，GPL-2.0-only）**只留 Windows 必须在 Ring 0 干的活：通过 MDL 把 BAR0（`MmNonCached`）和 BAR2（`MmWriteCombined`）映射到用户态；管 WDF DMA Enabler 和连续 DMA 缓冲；接 PLX 共享 INTx DBIC 门铃中断并用 DPC 唤醒用户态；驱动 PLX GPIO 做复位和电源键（`Reset.c`，区分 VCA1 VV 和 VCA2 MV 语义以及 2000 ms 去抖）；配 PLX A-LUT 和对端 peer A-LUT 窗口（`Alut.c`）。
  - 早期踩过一个大坑：`vcawf.inf` 如果把 PLX 的 PCI-to-PCI 桥（`10B5:8749` / `8717` / `87A0..B1`）也绑上，Windows 的 `pci.sys` 就不再转发配置周期，下游整棵节点树直接消失。现在的 INF 已经把桥全删了，只绑端点和 DMA。
- **用户态引擎（`engine/`，纯 C + Wintun）**把协议栈全放在 Ring 3：VirtIO 环和 kvec 传输（`vca_vring.c`、`vca_kvec.c`、`vca_engine.c`）、接 Wintun 虚拟网卡的 VirtIO-net 数据面（`vca_net*.c`、`vca_tap.c`、`third_party/wintun/wintun.h`）、`vcablk` 块设备后端（`vca_blk.c`、`vca_blk_media.c`）、宿主主程序 `tools/t9_runner.c`、软件模拟器 `vca_sim.c`，外加 10 个独立单元测试（`tests/`）。
- **硬件规格和踩坑笔记（`docs/`）**：PLX87xx 寄存器、LBP 节点生命周期、VirtIO VOP 协议、S2600WF 记录，还有 33 篇脱敏后的实战笔记（包括 VCA2 在 Server 2025 上通过 `vcablk` 启动并通 ping 和 SSH、VCA1/VCA2 GPIO 差异、A-LUT 十进制坑、RID-LUT 拓扑、IOMMU 问题、`vop.ko` PLT32 重定位、`vcablk` 死锁分析等）。

## 目前跑到了什么程度

- `vcawf.sys` 在 VS 2022 (17.14) + WDK 10.0.26100 下 0 错误编过，同一台机器上同时插 VCA1（`SUBSYS_1002`）和 VCA2（`SUBSYS_1004`）都能正常绑定（`problem=0`），BAR 映射、GPIO 读写和卡型门禁都测过了。
- 用户态引擎这边，VCA2 节点已经能走 `vcablk` 启动并经 Wintun 和 Windows Server 2025 互通 ping 与 SSH（记录见 [docs/notes/vca2-ping-ssh-works.md](docs/notes/vca2-ping-ssh-works.md)）。
- 丑话说在前面：这还是个开发/实验阶段的工程，不是带正式签名的成品包。上机得开测试签名（`bcdedit /set testsigning on`），BIOS 里也得关掉 VT-d 和内核 DMA 保护，因为 Windows 没有 Linux 的 `pci_add_dma_alias`，开着 IOMMU 处理不了 PLX 的 DMA alias。

## 编译和安装

环境需要 Visual Studio 2022 Build Tools (17.14)、Windows SDK 10.0.26100、WDK 10.0.26100 (25H2)，还要勾选 VS 组件 `Component.Microsoft.Windows.DriverKit.BuildTools`（别拿 WDK 28000/26H1 混装，那是给 VS 2026 的）。

BIOS 里关掉 Secure Boot 和 VT-d / 内核 DMA 保护，管理员命令行开测试签名并重启：

```bat
bcdedit /set testsigning on
```

编译驱动：

```bat
cd driver
build.cmd Debug
```

产物会出在 `driver\bin\x64\Debug\vcawf\`（`vcawf.sys`、`vcawf.inf`、`vcawf.cat`）。管理员 PowerShell 导入测试证书并安装：

```powershell
Import-Certificate -FilePath driver\bin\x64\Debug\vcawf.cer -CertStoreLocation Cert:\LocalMachine\TrustedPublisher
pnputil /add-driver driver\bin\x64\Debug\vcawf\vcawf.inf /install
```

编译用户态引擎和单元测试：

```bat
cd engine
build.cmd
```

跑真实 Wintun 网卡时，自己去 [wintun.net](https://www.wintun.net/) 下官方 x64 版 `wintun.dll` 放到 exe 旁边。

清旧版 DriverStore 包、IOCTL 定义和 P1/P2 实机读数记录都写在 [driver/README.md](driver/README.md)。

## 协议

GPL-2.0-only（[LICENSE](LICENSE)），硬件寄存器常量和协议定义来自 Intel VCA Software Stack（GPL-2.0）。
