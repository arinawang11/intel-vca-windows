---
name: vca2-rx-ring-descriptor-leak
description: VOP 宿主 RX 环描述符只增不减，投递 512 次后永久失败，表现为 rx 冻结、re-post refused
metadata:
  node_type: memory
  type: project
  originSessionId: 175cf619-7b92-4a9e-9f2f-a1626de497b4
  modified: 2026-11-14T11:31:38.652Z
---

`engine/src/vca_net_dev.c` 的 RX 环 `dev->rx` 从不释放描述符：`vca_ring_complete()`
只在 TX 路径被调用（`vca_net_dev.c:359,361`），所以 `desc_inflight` 单调增长。
`vca_ring_add()` 的判满是 `desc_inflight + 2 > num`，每次 `vca_net_rx_post()` 消耗
2 个描述符（hdr + payload），环容量 1024 → 第 512 次投递后永久失败。

**Why:** 症状极具误导性。`netsvc_n2.log` 里 `rx` 从 40 涨到 512 后冻结，同时
`peer used_idx` 继续推进、进程不退出、日志里只有零星 `WARN re-post of head 992..1022
refused`（16 条，每 200 s 一条，很容易被当成噪声）。仅看"进程跑了 9243 秒"会误判
链路健康。真正的判据是 `rx` 计数是否还在涨。

**How to apply:** 诊断 VOP 数据面停滞时，先看 `rx` 是否恒定不变；若恒定且
`peer used_idx` 仍在推进，就是宿主侧账目泄漏而非节点故障。修复是新增
`vca_ring_release()`（只归还描述符，不写 used 环——RX 环的 used 环无读者，真正完成
走 kvec used 环），在 `vca_net_rx_begin()` 收割时调用。回归测试在
`tests/vring_test.c` 的 `[descriptor exhaustion]` 段。相关 [[vca2-vop-tx-wedge]]。

**修复后实测（2026-11-14）：** `--serve` 模式 `rx` 从 23 稳定涨到 1325（越过 512
近 2.6 倍），`refused` 全程只有启动时 1 条；`--tap` 桥接模式在 200 包连续 ping
负载下 `rx 962 / to-win 933 / from-win 265`，0% 丢包。修复确凿。
