---
name: vca2-ping-ssh-works
description: VCA2 节点 ping/SSH/外网已全部打通，关键是把 vop 帧经 Wintun 桥进 Windows 栈并配 10.0.2.2/24
metadata:
  node_type: memory
  type: project
  originSessionId: 175cf619-7b92-4a9e-9f2f-a1626de497b4
  modified: 2026-11-14T11:31:00.618Z
---

2026-11-14 实测达成：宿主 ping 10.0.2.15 通（200/200 包 0 丢），
`ssh -i C:\vca_p2\vca_node_key root@10.0.2.15` 登录成功（`vca-mint`，6.8.0-149-generic），
节点经 NAT 能访问上游 `192.168.10.1`（HTTP 200）。

**Why:** `--serve` 模式只应答 DHCP 和 ARP，vop 帧从不进 Windows 网络栈，
所以节点拿得到 IP 却 ping 不通。架构文档 `spec/00-architecture.md:169` 早就写明
「Wintun 是 L3，MVP 用静态 IP + 宿主路由/NAT」，本机 `wintun.sys` 0.14 已装。

**How to apply（三条缺一不可）：**
1. **桥接**：`t9_runner_mg.exe ... --tap`（`be_net.cmd` 已改）。剥掉 14 字节以太头把
   IP 包塞进 Wintun，回程补以太头发出。ARP 仍由 `ServeFrame` 手工应答，因为 TUN
   侧没有 MAC，Windows 永远不会为 10.0.2.2 发 ARP。
2. **配地址**：`vca_tap_open()` 只建适配器、**不带 IP**。必须再调
   `vca_tap_configure()`（`CreateUnicastIpAddressEntry`）给 10.0.2.2/24，
   否则 Windows 既不消费注入的包也不路由到节点。适配器生命周期绑定持有它的进程，
   进程退出即消失，所以后端必须常驻。
3. **外网**：`Set-NetIPInterface -Forwarding Enabled`（VCA Node + 上行网卡）
   \+ `New-NetNat -InternalIPInterfaceAddressPrefix 10.0.2.0/24`。

**坑：**
- 节点 ping 不到 10.0.2.2 是**正常**的 —— TUN 端点不是一台回 ICMP 的主机。
  判据看 `to-win`/`from-win` 计数是否增长，不是看 ping 网关。
- 设备页被 `--clear` 清空后，节点 virtio-net **不会重新 probe**，只能重启节点。
- 1.1.1.1 这类公网地址不通是本环境出口限制，不是 NAT 问题；用上游
  `192.168.10.1` 验证转发即可。

相关 [[vca2-rx-ring-descriptor-leak]]、[[vca2-node-image-no-sshd]]、[[vca2-no-card-ssd]]。
