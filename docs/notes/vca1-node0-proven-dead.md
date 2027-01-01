---
name: vca1-node0-proven-dead
description: VCA1 任何节点被电源脉冲断电后都无法重新引导；VV 复位与 MV 电源键机制完全不同（node_up 在 VCA1 上用错了位）
metadata:
  node_type: memory
  type: project
  originSessionId: 175cf619-7b92-4a9e-9f2f-a1626de497b4
  modified: 2026-11-17T10:16:18.909Z
---

2026-11-16 对 VCA1 node0 做了本轮此前从未做过的两类直接测量，结论是**宿主侧手段已穷尽，node0 的 CPU 确实不执行任何代码**。

## 决定性实验：SPAD[2] 活体探针

`SPAD[2]`（`i7_READY`，`reg_base+0xC74`）由节点自身固件持续改写。向三个节点写同一个哨兵值：

| 节点 | 写入 | 回读 |
|---|---|---|
| node0 | `0xDEADBEEF` | **`0xDEADBEEF`（原样保留 30s）** |
| node1 | `0xDEADBEEF` | `0xDE000002`（固件改写高字节、重发状态）|
| node2 | `0xDEADBEEF` | `0xDE000002`（同上）|

工具本身已验证精确写入（node0 上 `0x12345678`/`0xA5A5A5A5`/`0x123` 均精确回读），所以 node0 的原样保留只能解释为"没有代码在写它"。

## 权威链路判据：Windows PCI 栈

`Get-PnpDeviceProperty` 读 `DEVPKEY_PciDevice_CurrentLinkWidth/Speed`（不是 MMIO 镜像）：

- node0：`Speed=1, Width=0` —— **Gen1 x0**
- node1/node2：`Speed=3, Width=4` —— Gen3 x4

> **但 `Width=0` 不能单独当死亡判据**：本机 VCA2（PCIROOT(17)）三个节点实测全是 `Width=0`，其中 node2 甚至 `Speed=2`。宽度 0 是这一设备族的常态读数，不是链路故障证据。**唯一可靠的活体判据是 SPAD2（`i7_READY`），因为它由节点 BIOS/驱动自己写。**

## 真实拓扑（LocationPaths 实测，非推断）

| 卡 | 根 | 上游 | 下游口 → 端点 |
|---|---|---|---|
| **VCA1** | `PCIROOT(AE)` | PEX8733 `175:0.0` | `176:8.0`→`177`(node0)、`176:9.0`→`178`(node1)、`176:10.0`→`179`→PEX8713→`181`(node2)、`176:11.0` |
| VCA2 | `PCIROOT(17)` | PEX8749 `24:0.0` | `25:8.0`→`26`(node0)、`25:9.0`→`28`(node1)、`25:11.0`→`29`→`30:1.0`→`31`(node2) |

端点 InstanceId 是 `VEN_8086&DEV_295x&SUBSYS_1002xxxx`（VCA1）/ `SUBSYS_1004xxxx`（VCA2）。**`VEN_1002` 是错的——那是子系统厂商 ID，不是 PCI 厂商 ID。**

## 纠正（本轮曾误判）

**BAR0 绝对偏移 `0x78` 不是链路判据。** node0 与 node1 在绝对 `0x78` 都读 `0x01030000`（gen3 x16），看起来像各自链路健康；实际那是同一颗 PLX 的**卡级共享寄存器块**，三节点同值。node2 因 BAR0=0 读到 `0x80430000`。判断链路必须用上面两个之一：Windows PCI 栈属性，或 `mmio_link_offset+0x78`（CPU1=`0x3D000`，CPU0/CPU2=`0x3F000`，`plx_main.c:952-953`）。

## 已排除（本轮实测，非推断）

- **PLX 端口寄存器块全量 4KB 对比**：node0 与活节点 n1==n2 的差异只有 4 处——`0x078` 链路、`0x160` bit17、`0xC74` SPAD2、`0xC80` SPAD5，全部是"节点未启动"的**结果**而非原因。`0x160` bit17 与节点死活 100% 相关（node0 + VCA2 三个未启动节点全是 `0x00020000`，n1/n2 是 0），驱动未定义该寄存器，但不是可写的控制位。
- **peer 窗口（reg_base+0x1000）首次做 n1==n2-vs-n0 比对**：15 项差异。除上述结果项外，新增 `0x0118/0x011C`（n0 `7f007f00` vs n1n2 `27002700`）、`0x01DC`、`0x0FA8`、`0x0FC4`，均为未启动的伴随现象。
- **Link Status 2（`reg_base+0x098` 高 16 位）**：node0 = `0x0001`（gen3 均衡一次都没跑完），node1/node2 = `0x001e`（均衡完成 + 四阶段全过）。链路层证据：node0 的 PHY 从未完成 gen3 equalization。配合 `training=0 / DLL_active=0`，端口已置为 idle 而非持续重训。
- **强制降速到 gen1 再训练**（此前所有 retrain 都保留 gen3 目标速率的盲点）：写 LC2 target speed = gen1 → 脉冲 Link Disable → 写 Retrain Link。结果**仍为 gen1 x0**，均衡不是失败的唯一原因。
- **Secondary Bus Reset 不可用**：该窗口头部是 Type-0（`0x3C` = Interrupt Line/Pin），**没有 Type-1 桥头，`Bridge Control` bit6 不存在**。曾误写 `0x3C`，写回的 `0x0158` 与写入值相同，无副作用。
- **PLX 自身 EEPROM**：`0x260 eep_prsnt[17:16]=1`（签名 OK）、CRC 无误、`0x624 GPIO=0x00000FFF` 全空闲。
- **物理三嫌**（用户确认）：跳线已分离、DIMM 在 Slot A、DIMM 取自原正常的 node2。
- **历史手段**（前几轮，脚本内注释可查）：复位 24ms/3s/8s/10s/20s、电源轨 5208ms/30s 掉电、GOLD 镜像 + 复位、GOLD + 真实掉电、整卡 CARD_RESET、PCI disable/enable 循环、上游链路重训勘测、Retrain Link(bit5)、Link Disable(bit4)。

## 窗口寻址（已交叉验证）

`vca_mmio.exe` 的偏移是**该设备 BAR0 内的偏移**。三个设备的 BAR0 各自独立（Windows 上分别是 bus 177 / 178 / 181），但每个 BAR0 里同时映射了 port0 窗口（`reg_base`=`0x3E000`）和 port1 窗口（`0x3C000`）。这就是为什么用 `DEV_2955` 读 `0x3E000` 会看到 node0 的设备 ID —— 那是同一 BAR0 里的另一个端口窗口，不是共享映射。

**证据**：同一偏移 `0x3E078`，`DEV_2954` 读 `0x00010000`（gen1 x0），`DEV_2956` 读 `0x00430000`（gen3 x4）。同偏移不同值 ⇒ 窗口独立。

因此**判一个节点自己的链路必须用 `该设备 reg_base + 0x078`**，即 node0/node2 用 `0x3E078`、node1 用 `0x3C078`。用 node1 去读 `0x3E078` 得到的是 node0 的链路，不是 node1 的。

`own+0x00..0x4C` 是 Type-0 头。`0x010` 是 BAR0 基址（`0xe13c0000`/`0xe12c0000`/`0xe10c0000`），`0x018` 的 bit30/31 是 BAR2 属性位。`0x3C` 是 Interrupt Line/Pin，**不是 Bridge Control** —— 本卡该窗口无 Type-1 桥头，故 Secondary Bus Reset 不可用。

## 拓扑定位（2026-11-16 新确立，把故障从"整卡"缩到"单端口"）

注册表 + PnP 父设备链实测：

| 节点 | bus | 父设备 |
|---|---|---|
| node0 | 177 | **PEX8733 下游口 @ (176,8,0)** |
| node1 | 178 | **PEX8733 下游口 @ (176,9,0)** |
| node2 | 181 | PEX8713 下游口 @ (180,0,0) |

node0 与 node1 **挂在同一颗 PEX8733 的不同下游口**：8 号口 gen1 x0（死），9 号口 gen3 x4（活）。同芯片、同电源、同上游 ⇒ 整卡级原因（EEPROM/跳线/供电/strap/BIOS 槽位）全部排除，故障在 **port 8 及其到 node0 的走线**。

## 窗口寻址（2026-11-16 二次修正：不是"交换机端口"，是 link_side 镜像）

**此前的"交换机端口窗口 / Type-1 桥头 / 真 SBR"结论全部作废。** 依据 `<repo>\spec\02-lbp-node-lifecycle.md` §2.1：

```
reg_base = 0x3E000 - port_id*0x2000 + link_side*0x1000     (plx_hw.c:330-332)
```

| 侧 | link_side | port_id | reg_base |
|---|---|---|---|
| 主机 | 0 | 0 | `0x3E000` |
| 主机 | 0 | 1 | `0x3C000` |
| **节点** | **1** | 0 | **`0x3F000`** |
| **节点** | **1** | 1 | **`0x3D000`** |

所以 `0x3F000` / `0x3D000` 是**同一端口的节点侧视图**，不是独立的交换机端口窗口。`0x3F03C` 读到的 `0x0100` / `0x010B` 也不是 Bridge Control，在节点侧窗口的 `+0x3C` 上不具 Type-1 语义 —— **此前那次"真 Type-1 桥 SBR"（`0x0100→0x0140`）作用对象是错的，实验无效，不能据此说"电流复位也救不回"**。

`0x3F000` 读出的 `id=0x29588086` 是 PEX8733 port 8 的设备 ID（链路伙伴），符合节点侧视图的语义。

正确用法：判某个节点自己的状态，只用**该设备自己的 `reg_base` 窗口**（node0/node2 用 `0x3E000`，node1 用 `0x3C000`），读 `+0x78` 链路、`+0xC74` SPAD2、`+0xC80` SPAD5。

## 2026-11-16 新增实验（全部实测，全部无效）

- ~~真 Type-1 桥 SBR~~：**作废**，`0x3F03C` 不是 Bridge Control（见上一节）。
- **`0x3F078` Link Disable + Retrain**：**作废**，那是节点侧视图的链路寄存器，不是上游端口控制。
- **强制 target speed = gen1 后重训**（`0x3F098` 低4位 = 1，此前所有 retrain 都保留 gen3）：仍 gen1 x0。
- **扩展配置空间 0x100–0x1000 全链遍历**：能力链完整（SN → AER → Power Budgeting → Secondary PCIe → VC → 2×Vendor），两端结构完全一致。
- **AER 状态全零**（Uncorrectable = 0，Correctable = 0，两端相同）：**这是关键否定证据** —— 若 PHY 曾进入训练并失败，硬件必记 Receiver Error / Training Error。零记录 ⇒ 端口**根本没进入训练状态**，配合 Link Status 2 = `0x0001`（均衡从未完成）与 `training=0 / DLL=0`。
- **端口能力全字段解码**：node0 与 node1 仅 port number（8 vs 9）不同。
- **`0x160` bit17 定位**：只在**端点窗口**出现（node0 `0x00020000`，交换机端口窗口为 0），确认是节点未启动的伴随状态位，不是端口控制位。

## 卡侧通道实测（BMC / 串口，2026-11-16）

主机是 **Intel S2600WFT**（带真 BMC + COM1/COM2）。全部实测，不是断言：

| 通道 | 实测动作 | 结果 |
|---|---|---|
| Windows IPMI WMI | 查 `Microsoft_IPMI` 实例 | `Active=True, BMCAddress=32`（BMC 存在且在线） |
| IPMI 命令接口 | 遍历 `root\wmi` 全部 IPMI 类 | 仅 EventTrace ×3 + 只读状态类 ×1，**无命令方法** |
| IPMI PDO | 管理员打开 7 候选路径 × 4 IOCTL | 全失败（err 2/3），驱动无 Win32 符号链接 |
| **COM1/COM2** | **实际打开，3 波特率 × 2.5 s 读取** | **零字节；CD/CTS/DSR 全 False** → 线路无电平，物理未接 |
| BMC LAN | `192.168.10.100:623` | 关闭；该 IP 开 22/80/443，是 Linux 主机 |
| 全网段 IPMI | .50 侧 nmap `-sU -p 623 192.168.10.0/24` | **零响应** |
| 装 ipmitool 直连 | 被权限分类器拒绝（写生产机 + 凭据探测） | 未执行，不绕过 |

## ★ 2026-11-17 关键复现：电源脉冲后节点停在 gen1 x0

**不是 node0 独有故障。** 对 VCA1 node1（当时 `i7_READY=0x04000001 UP`）跑 `node_up.cmd 1 VCA1`，脉冲后：

| 节点 | 链路 `reg_base+0x78` | i7_READY | 是否被脉冲过 |
|---|---|---|---|
| node0 | `0x00010000` gen1 x0 | `0` | 是 |
| **node1** | **`0x00010000` gen1 x0** | **`0`** | 是（11/17 00:11，前为 UP） |
| node2 | `0x00430000` gen3 x4 | `0x04000001` | **否（从未碰过）** |

node1 脉冲后与 node0 **完全同构**。node2 全程未碰，保持 UP。

**因果链：GPIO 断电脉冲 → PCIe 链路回落到 gen1 x0 → 节点与宿主通路断 → BIOS 跑不了 → 不写 i7_READY。** 重复 3 轮 `vca1_node1_link_cycle.ps1` 配方（5208ms+208ms ×3，每轮等 60s）**无效**，链路仍 gen1 x0。

### 已证伪的恢复手段（2026-11-17 实测）

- **VV CPU1 RESET（GPIO bit2）脉冲 24ms**：`0x0FFF→0x0FFB→0x0FFF` 执行正确，链路与 i7_READY 不变。
- **GOLD 镜像**：`vca_goldboot ... gold` 在 VV 上直接报 `GPIO_LINE failed: 1` —— **工具拒绝执行**，因为 VV 的 bit2 同时是 CPU1 RESET 与 GOLD_BIOS_UPDATE，无法分离。VCA1 没有可用的 GOLD 恢复路径。
- **`node_up` 完整流程**：在 "did not come UP" 处正确地中止，未写 bootparam/后端。
- **手动后半段**（清 bootparam、握手、A-LALUT、SPAD 序列）：`vca_memwrite` 报 `readback mismatches 262144`，但**这是无效判据**——活节点 node1/node2 同样 mismatch，因为 A-LUT 未使能时该窗口本就不可写。

### 重要工具缺陷（2026-11-17 已修复）

`vca1_node1_link_cycle.ps1`（11/16 06:09）的链路判据有 **正则 bug**：`$o -match '= (0x...)'` 会匹配输出里的 `reg_base=0x3c000` 而非真正的 `0x3c078 = ...`，导致它打印出非法的 `gen=9 width=20` 并永远判"无好链路"。

**修复后实测原始输出**（证明 bug 成因）：
```
... port=1 reg_base=0x3c000 len=0x40000   0x3c078 = 0x00010000 matched 1 device(s)
```
`reg_base=0x3c000` 确实排在前面。修复为精确匹配 `'0x3C078 = 0x([0-9a-fA-F]{8})'` 后正确输出 `gen=1 width=0`。`Get-Spad2`/`Read-Gpio` 同样修正为 `'0x00624 = 0x...'` 和 `'SPAD\[2\]...'`。

### ★ 2026-11-17 关键纠正：VV 与 MV 的复位机制根本不同

读源码（`plx_main.c:1118-1127`、`plx_hw.c:1094-1119`、`plx_hw.c:1199-1207`）确认：

| | MV/VCA2 | VV/VCA1 |
|---|---|---|
| 首次启动 | `plx_init_vca_g2_gpios()` + `kthread_run(plx_first_boot_mgr)`（**电源循环：5208ms 长按 + 208ms 短按**） | `plx_card_reset()` → **24 ms 复位脉冲** |
| 电源按钮 bit8/9/10 | 支持 | **不支持**（`plx_hw.c:1203` 静默跳过；`1155` 报错） |
| BIOS 恢复选择 | bit4/5/6 = `BIOS_RCV_MODE` | **无**，bit4/5/6 是 `SMB ID0/1/2` |
| `plx_turn_rcv_mode()` | `_clear_bit(plx_bios_rcv_bits[])` | **静默空实现**（`plx_hw.c:1222-1224` 两个分支都不进） |

**所以 `node_up.cmd`→`gpio_pulse.ps1`→`vca_pulse.exe` 在 VCA1 上按的是 VV 无语义的电源键位。** 真正的 VV 复位是 `VcawfResetNode`：`IOCTL_VCA_RESET_NODE` → `VcaResetBitFromNode(NodeIndex, VCA_CARD_VV)` → VV bit1/2/3，`VCA_RESET_PULSE_MS=24` + `VCA_RESET_SETTLE_MS=100` + 2000ms 去抖。

**2026-11-17 实测 VV 原生复位对 node0 无效**：`vca_nodeop DEV_2954 SUBSYS_1002 reset 0` → `RESET_NODE node 0 ... done`，exit=0，90 s 内 `i7_READY` 始终 `0`、链路始终 gen1 x0。

> **工具调用陷阱**：`vca_nodeop` 必须传**三个独立参数** `vca_nodeop DEV_2954 SUBSYS_1002 reset 0`。传预拼接的 `"DEV_2954&SUBSYS_1002"` 会让它拼成 `DEV_2954&SUBSYS_1002&reset`，报 `no device matching`（`vca_nodeop.c:187-197` 自己会拼 `&`）。

### ★ 2026-11-17 关键纠正：3 轮电源循环没有打死 node1

此前摘要称 `vca1_node1_link_cycle.ps1` 的 3 轮循环（11/16 06:09）打死了 node1。**这个因果是错的**：node1 在 11/17 00:00 仍是 `0x04000001 UP`，即循环后存活了约 42 小时。真正打死它的是 `node_up.cmd 1 VCA1`（11/17 00:11）。

**`node_up` 比 link_cycle 多做了两件事**，是下一步最有价值的排查方向：
1. `fix_ridlut.ps1 -Card VCA1 -Node 1` — 写 RID LUT（`0x3CDB4/0x3DDB4/0x3DBB4/0x3DBB8` 等）
2. `t9_runner_mg.exe DEV_2955 SUBSYS_1002 --clear` — 清设备页

### 死/活节点的硬判据：`+0x98`（Link Status 2）peer 窗口

2026-11-17 全窗口对照实测（`vca1_deadvs_live.ps1`，只读）：

| 节点 | host `+0x78` | **peer `+0x98`** | host `+0x160` | i7_READY |
|---|---|---|---|---|
| node0 | `0x00010000` gen1 x0 | **`0x00010003`** | `0x00020000` | `0` |
| node1 | `0x00010000` gen1 x0 | **`0x00010003`** | `0x00020000` | `0` |
| node2 | `0x00430000` gen3 x4 | **`0x001E0003`** | `0x00000000` | `0x04000001` |

**`+0x98` 高 16 位 `0x0001` vs `0x001E` 是最干净的生死判据**（gen3 均衡四阶段是否跑完）。node1 已与 node0 完全同构。三节点 SPAD0/1（`0x97cff000`/`0x97cfd000`/`0x97cfe000` + 高位 `4`）都正常，证明宿主→节点 BAR0 通路无碍。

**GPIO 恒为 `0x00000FFF`（idle）**，本次所有操作（含 3 轮循环、VV 原生复位）后均如此，无位残留。

### 三条 SPAD 事实（VCA1 卡内对照，`SUBSYS_1002`）

SPAD0/1（宿主写的 DP 地址）三节点都被写好（`0x89AFD000`/`0x89AFE000`/`0x89AFF000` + 高位 `4`），所以**宿主→节点 BAR0 通路正常**。差别只在 SPAD2/SPAD5。

`reg_base` 严格差异（node0 端点 vs node1 端点，512 word 全量）只有 **9 处**，且全部可解释：设备 ID、BAR0 基址、BAR2 属性、Interrupt Line、VSEC port number、**链路 `+0x78`**、链路伙伴 ID、**`+0x160` bit17**、port number。**没有任何"配置被写坏"的痕迹。**

## 2026-11-16 结论修正：node0 停在 BIOS 阶段，不是"链路死了"

VCA1 卡内三节点实测（`SUBSYS_1002`，各自 `reg_base`）：

| 节点 | SPAD0/1（宿主写） | SPAD2 `i7_READY` | SPAD5 | 链路 `+0x78` |
|---|---|---|---|---|
| node0 | `0x89AFD000` / `4` ✓ | **`0x00000000`** | **`0`** | **`0x00010000` gen1 x0** |
| node1 | `0x89AFE000` / `4` ✓ | `0x04000001` | `1` | `0x00430000` gen3 x4 |
| node2 | `0x89AFF000` / `4` ✓ | `0x04000001` | `1` | `0x00430000` gen3 x4 |

**SPAD0/1 三节点都被宿主写成功**（`lbptrace` 也确认 DP 映射成功、`0x89afd000` 精确写入），所以宿主→节点的窗口可写、DDR 基址已发布。差别只在**节点固件没写 SPAD2**。

按 `spec/02-lbp-node-lifecycle.md` §1.2 状态图和 §4.1 握手时序：

- `i7_READY = 0x000000` = **`bios_down`** —— **节点 BIOS 连 `UP(0x1)` 都没写**（第 4 步："BIOS 运行完，`i7_READY <- UP(0x1)`"）
- node1/node2 的 `0x04000001` = 协议 v0.4（bit26）+ `UP(0x1)`，即 BIOS 已跑完、在等握手
- SPAD7 `i7_ERROR = 0` = `NO_ERROR`，BIOS **没报错就停住了**（不是"报错后退出"）

**这不是链路故障，是 node0 的 BIOS/UEFI 没有执行到那一步。** 之前把"gen1 x0"当死因是错的（VCA2 三节点全 `Width=0` 却正常）。

`0x3EC90 = 0x0000AE00` 在 node0 与 node1 **同值**，不是差异项（此前误当差异）。

### 用户提供的关键独立信息

**VCA1 内存配置 = node0 8GB / node1 16GB / node2 16GB。** node0 是唯一内存配置不同的节点，也是最可能让 BIOS 卡在内存初始化的变量。

## 剩余嫌疑（均在 PLX 窗口之下，宿主侧不可达）

node0 的 CPU 本体、其 16MB SPI flash（UEFI 内容损坏/空白），或 PEX8733 port 8 到 node0 之间的走线/连接器损伤。AER 全零说明是**电气层从未建立**，不是训练协议失败 —— 这更指向走线/连接器/PHY 供电，而非固件内容。诊断需要卡侧 UART 排针接线、SPI 编程器读 flash、或示波器测 port-8 差分对。三者都需要人手接触硬件。

相关：[[vca1-node0-link-width-zero]]、[[vca1-jumper-short-fake-death]]、[[vca1-node-window-mapping]]、[[vca1-gpio-writable-all-bits]]
