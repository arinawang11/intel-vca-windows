# intel-vca-windows

[English](README.md) | **简体中文**

面向 Windows（Windows Server / Windows 10/11 x64）的 **Intel Visual Compute Accelerator（VCA1 / VCA2）** 原创 **KMDF 内核驱动（`vcawf.sys`）**、**用户态 C 协议/VirtIO/BlockIO/Wintun 引擎**、单元测试套件与底层硬件逆向文档。

> 如果你在找可直接用于 24/7 生产的 **Linux 6.x / 7.0** 全栈 18 模块驱动，请看姊妹仓库：**[arinawang11/intel-vca-linux](https://github.com/arinawang11/intel-vca-linux)**。

## 架构设计：极简内核代理 + 全协议用户态引擎

与 Intel 原厂 Linux 驱动（18 个内核模块全塞在内核态）不同，本 Windows 方案刻意将内核态做到最薄：

1. **KMDF 内核驱动（`driver/` → `vcawf.sys`，KMDF 1.15，GPL-2.0-only）**——只做 Windows 必须在 Ring 0 完成的事：
   - 映射 BAR0（`MmNonCached` MMIO）与 BAR2（`MmWriteCombined` 窗口）到用户态；
   - 管理 WDF DMA Enabler 与连续 DMA 内存分配；
   - 响应 PLX 共享 INTx DBIC 门铃中断并通过 DPC 唤醒用户态；
   - 驱动 PLX GPIO 复位与电源键模块（`Reset.c`，精确区分 VCA1 VV 与 VCA2 MV 语义及 2000 ms 去抖）；
   - 配置 PLX A-LUT 与对端 peer A-LUT 地址翻译窗口（`Alut.c`）。
   - **修复致命 Windows PnP 桥绑定坑（`vcawf.inf`）**：绝不绑定 PLX PCI-to-PCI 桥功能（`10B5:8749`/`8717`/`87A0..B1`），交回 `pci.sys` 正常枚举卡内全部下游节点端点。
2. **用户态引擎（`engine/` → 纯 C + Wintun）**——在 Ring 3 实现完整 VCA 协议栈：
   - VirtIO 环与 kvec 传输层（`vca_vring.c`、`vca_kvec.c`、`vca_engine.c`）；
   - VirtIO-net 数据面 + Wintun 虚拟网卡桥接（`vca_net*.c`、`vca_tap.c`、`third_party/wintun/wintun.h`）；
   - `vcablk` 块设备后端（`vca_blk.c`、`vca_blk_media.c`）；
   - 完整宿主运行器（`tools/t9_runner.c`）、软件模拟器（`vca_sim.c`）及 **10 套独立 C 单元测试**（`tests/`）。
3. **一手硬件规格与排障笔记（`docs/`）**：
   - 完整 PLX87xx 寄存器规格、LBP 节点生命周期、VirtIO VOP 协议细节、S2600WF 点亮记录，以及 33 篇精选脱敏硬件笔记（含 VCA2 在 Windows Server 2025 上通过 `vcablk` 启动并打通 **ping + SSH** 的实录、VCA1 vs VCA2 复位/GPIO 差异、A-LUT 陷阱、RID-LUT 拓扑、IOMMU 冲突、`vop.ko` PLT32、`vcablk` 死锁复盘等）。

## 当前状态与定位说明

- **KMDF 驱动（`vcawf.sys`）**：已在 **VS 2022 (17.14) + WDK 10.0.26100** 编译通过，实机同时绑定 VCA1（`SUBSYS_1002`）和 VCA2（`SUBSYS_1004`）端点且 `problem=0`，完成 P1/P2 硬件读数与 GPIO 初始化验收。
- **用户态引擎（`engine/`）**：已完成 VCA2 `vcablk` 引导 + Wintun 网络打通（Windows 宿主实测 **ping 与 SSH 可用**，见 [docs/notes/vca2-ping-ssh-works.md](docs/notes/vca2-ping-ssh-works.md)）。
- **定位**：属于硬核驱动开发/实验研究项目（需开启 Windows 测试签名 `testsigning on` 并在开发期关闭 VT-d/IOMMU，因 Windows 缺少 Linux 的 `pci_add_dma_alias`）。若追求开箱即用的长期稳定生产部署，推荐使用 [intel-vca-linux](https://github.com/arinawang11/intel-vca-linux)。

## 编译与安装快速开始

### 环境要求
- **Visual Studio 2022 Build Tools (17.14)** + **Windows SDK 10.0.26100** + **WDK 10.0.26100 (25H2)** + VS 组件 `Component.Microsoft.Windows.DriverKit.BuildTools`；
- BIOS 关闭 **Secure Boot** 与 **VT-d / 内核 DMA 保护**；
- 管理员命令行开启测试签名并重启：
  ```bat
  bcdedit /set testsigning on
  ```

### 编译并安装 KMDF 驱动
```bat
cd driver
build.cmd Debug
```
安装测试证书与驱动包（管理员 PowerShell）：
```powershell
Import-Certificate -FilePath driver\bin\x64\Debug\vcawf.cer -CertStoreLocation Cert:\LocalMachine\TrustedPublisher
pnputil /add-driver driver\bin\x64\Debug\vcawf\vcawf.inf /install
```

### 编译用户态引擎与单元测试
```bat
cd engine
build.cmd
```
*（运行真实 Wintun 网卡模式时，请从 [wintun.net](https://www.wintun.net/) 获取官方 x64 `wintun.dll` 放在可执行文件同目录。）*

详细编译排错、DriverStore 旧包清理、IOCTL 契约与实机验收日志见 [driver/README.md](driver/README.md)。

## 协议

本仓库遵循 **GNU General Public License v2.0（`GPL-2.0-only`）**（[LICENSE](LICENSE)），因硬件寄存器常量与协议定义源自 Intel VCA Software Stack（GPL-2.0）。
