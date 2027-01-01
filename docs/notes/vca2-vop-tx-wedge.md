---
name: vca2-vop-tx-wedge
description: 宿主复位 virtio slot 会触发节点 vop 的 ENODEV 泄漏，节点 TX 永久卡死，只能重启节点
metadata:
  node_type: memory
  type: project
  originSessionId: 320b5b35-cc81-452c-b0a5-b2b58fe5b7f9
  modified: 2026-11-12T07:17:41.911Z
---

VCA2 节点侧 vop 驱动在宿主复位/重新 offer virtio 设备时会永久丢失发送能力：若复位时 guest 恰好有帧在途（典型是 NetworkManager 的 DHCP DISCOVER），`vop_common.c:1040-1048` 的 `transfer()` 在 `transfer_wait()` 返回 -ENODEV（`cdev->ready` 被清）后直接 `goto end`，既不 `transfer_done(item)` 也不归还 DMA ring item。此后 vrd 线程永远取不到可推进的 item，guest 的 DHCP/ARP 再也不会到达宿主。

节点内核日志的判据：`vop vop-dev0255: transfer transfer_wait error -19 , item->id 0`（-19=ENODEV），之后即使宿主持续 post 16 个接收 kvec、每 30 s 发 ARP 探测，`rx` 恒为 0。GUI 侧 NetworkManager 会每 45 s 报 `ip-config-unavailable` 循环。

**Why:** 2026-11-12 实测：一次性 `net_up.cmd` 二次 offer（复位运行中的设备）就让 node2 网络彻底死掉，之后连续 4 次重新 offer、120 s 以上服务窗口都无法恢复，只能用 `boot_img.cmd`（vca_pulse 冷启动）救回。重试 offer 只会再制造一次复位竞争，不会清除已泄漏的 item。

**How to apply:**
- 常驻网络后端（`t9_runner_mg DEV_2956 SUBSYS_1004 --serve`）一旦启动，就不要在 guest 运行时 kill 后重启；只能保持存活。冷启动后的单次 offer 是安全的：此时没有复位动作，首帧即使早于接收缓冲也不会报 -ENODEV，guest 会在 1–32 s 内重试 DHCP 命中已 post 的缓冲。
- **设备页 DP 跨节点重启保留**：服务被杀留下的 slot 会在 guest 启动时被 vop 探测到（rings 已随进程死亡），eth0 起不来、NetworkManager 卡 D 状态，再 offer 也救不回。因此冷启动前必须先 `t9_runner_mg DEV_2956 SUBSYS_1004 --clear`（`boot_img.cmd` 已内置在 vca_pulse 之前）；正确顺序：clear → 冷启动 → 等 guest 起来（blockio 日志出现 WRITE）→ `net_up.cmd` 单次 offer。
- `C:\vca_p2\net_up.cmd` 的规则：服务在跑就不动；DP 里还有活 slot 就拒绝并提示重启；否则只 offer 一次，30 s 无 `rx [1-9]` 直接报"需重启节点"，不再循环重试。
- 注意 cmd 的 `start prog >log` 不会把重定向传给子进程（服务其实在跑、日志为空，看似"没流量/卡死"）；启动要用 `powershell -NoProfile -Command "Start-Process ... -RedirectStandardOutput ..."`。
- 根治方向是节点驱动补一行：`transfer_wait` 出错时也要 `transfer_done(item)` 归还 item（需重建 vop.ko 并写入节点镜像）。
- 相关：[[vca2-rid-lut-topology]]
