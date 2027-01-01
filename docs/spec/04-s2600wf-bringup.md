# 04 · S2600WF 到货核对与 bring-up

## 1. 先确认你买到的是什么

| 形态 | 说明 | 影响 |
|---|---|---|
| S2600WF **主板** | 只有板子 | 需要自备 2U 机箱、riser、导风罩、电源 |
| R2000WF **整机**（R2208WF / R2308WF / R2312WF） | 官方 QVL 形态 | 确认随机是否含 riser 和导风罩 |

QVL 要求的是**整机 + 指定配件**，不是单主板。

## 2. 官方 QVL 必需配件

| 配件 | 型号 | 必需性 | 说明 |
|---|---|---|---|
| 2U 双槽 PCIe riser | **A2UL16RISER2**（MM# 934886） | 必需 | 1×x16 + 1×x8；**随附一根 12V AUX 线** |
| 高风量导风罩 | **AWFCOPRODUCTAD**（MM# 961767） | 必需 | VCA 是被动散热，没有它风会从卡旁边短路 |
| 导风罩支架套件 | **AWFCOPRODUCTBKT**（MM# 961675） | 官方 GPU 配置要求 | 含运输支架 + 非 Intel GPGPU 固定件 |
| 12V AUX 电源线 | **AXXGPGPUCABLE** | 视 riser 是否附带 | 从主板两个 12V 辅助接口取电 |
| VCA 软件 | **≥ 2.0.x**（我们有 2.3.26） | 必需 | — |
| 电源 | 1100 W / 1600 W 冗余 | 必需 | 单卡 235 W，双卡 470 W |

**供电是关键**：配置指南原文——riser 槽 1/2 每槽最多只给 **75 W**。VCA 是 235 W，必须从主板两个 12V 辅助接口经 `AXXGPGPUCABLE`（或 riser 随附的 12V AUX 线）直接给卡供电。只插 riser、不接辅助线，卡不会工作。

**双卡**：需要两个 A2UL16RISER2（riser #1 和 #2），每张卡各接一根 12V AUX。

## 3. BIOS 设置（到货后逐项核对）

菜单路径：**Advanced > PCI Configuration**（Intel Xeon Scalable BIOS Setup User Guide 3.3.7）

| 项目 | 目标值 | 说明 |
|---|---|---|
| **Memory Mapped I/O above 4 GB** | **Enabled** | 允许 64-bit 设备分配到 4G 以上 |
| **MMIO High Base** | **56T**（默认） | 可选 56T/40T/24T/16T/4T/1T |
| **Memory Mapped I/O Size** | **256G**（或 1024G） | 可选 Auto/1G/4G/16G/64G/256G/1024G |
| Boot Mode | UEFI | — |
| VT-d | Linux 阶段 Enabled；Windows 驱动开发期可关闭 | 关闭可绕开 DMA alias 问题 |
| Secure Boot | 测试签名阶段 Disabled | — |
| PCIe ASPM | Disabled | 避免链路省电导致枚举异常 |
| BIOS 版本 | 更新到该板最后一版 | 早期 BIOS 可能没有大 MMIO 选项 |

官方警告（原文）：**如果系统请求的 MMIO size 大于所选值，系统无法正常工作**。所以不要选 Auto 以下的小值；单卡 12 GB，选 256G 有充足余量。

如果设备数不对，再试 `ARI Support` / `SR-IOV Support`；这两个不是 VCA 官方要求，只作为枚举异常时的排查项。

## 4. 实验 0：裸机枚举（Linux Live USB）

在 S2600WF 上插卡，用 Ubuntu Live 启动，运行：

```bash
bash /media/*/exp0-enumerate.sh
```

或手工：

```bash
lspci -nn | grep -cE '10b5:|8086:295[4-9aA]'   # 期望 13
lspci -nn | grep -E '10b5:|8086:295'
lspci -vv -s 84:00.0 | grep -E 'Region|FLReset|LnkSta'
dmesg | grep -iE 'BAR|bridge window|failed to assign' | tail -30
```

判据：

| 现象 | 结论 |
|---|---|
| 设备数 = 13，三个节点各有一个 4 GB prefetchable BAR 且已分配 | 通过 |
| BAR 显示 `not assigned` / `no compatible bridge window` | BIOS 的 MMIO size 没设对，回 BIOS |
| 设备数 < 13 | 检查 riser、供电、Above 4G |
| 启动过程卡死/重启 | 判死，记录并停 |

## 5. 实验 1：官方 Linux 栈

1. 装 CentOS 7.4（Dell/Intel 都支持）或 Ubuntu 16.04.3
2. 安装 VCA 2.3.26 宿主包
3. 验证：

```bash
vcactl list
vcactl boot 0 0 vca_baremetal_<version>.img
vcactl network ip 0 0
ssh root@<ip>          # 默认密码 vista1
vcactl temp 0 0        # 读节点温度
```

三个节点都能起来 = 硬件、BIOS、供电、散热全部通过。

## 6. 实验 2：Windows 节点镜像

在调研机上用套件里的 `vca_create_windows_image.ps1` + `buildwin10.txt` 造镜像（需 ADK、VirtualBox、Win10 ISO），拷到 S2600WF，按软件指南 4.5.5.2 启动，RDP 登录（Administrator / `vista12#`）。

## 7. 常见失败

| 症状 | 可能原因 |
|---|---|
| 设备只出现 PLX 上游口，没有下游设备 | riser 供电不足 / Above 4G 未开 |
| 三个节点中某一个不出现 | 该节点 BAR 分配失败 / 卡上 DIMM 未插好 |
| `vcactl temp` 读不到 | 节点未上电 / LBP 未握手 |
| 风扇狂转但节点不启动 | 复位脉冲正常，LBP 镜像路径不对 |
| 系统随机重启 | 235 W 供电不足，检查 PSU 与线缆 |
