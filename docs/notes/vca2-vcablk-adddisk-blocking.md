---
name: vca2-vcablk-adddisk-blocking
description: 卡侧 vcablk 用一个 work item 串行处理所有命令，add_disk 会阻塞后续命令，宿主必须在等 ack 时继续服务已启用的盘
metadata:
  node_type: memory
  type: project
  originSessionId: 320b5b35-cc81-452c-b0a5-b2b58fe5b7f9
  modified: 2026-11-12T18:52:13.782Z
---

卡侧驱动 `vcablk_probe_work`（`<repo>\src\modsrc\vca\blockio\vcablk\vcablk.c:338`）在一个 work item 里遍历所有 `devs[i].command` 并同步执行；`CMD_RUN` 最终调用 `add_disk()`（`vcablk_disk.c:1031`），而 add_disk 会做分区扫描、阻塞等待读请求被宿主服务。因此：

- 只要 add_disk 没返回，后面排队的命令（例如另一块盘的 `CMD_CREATE`）根本不会被处理；
- 宿主若只轮询 ack 而不服务已 RUN 的盘，就会死锁，直到超时后回到服务循环才解开。实测（2026-11-13）：dev1 的 CMD_CREATE 在 guest t=2.5 s 入队，add_disk 卡了 21 s，宿主 20 s 超时后放弃，guest 在 23.6 s 才处理并 14 ms 内完成，ack 正好落在窗口之后。

**Why:** 这是单 work item 的队头阻塞，不是 guest 慢、也不是环深/门铃问题；放宽超时（2 s→20 s→60 s）都治不好，反而会永久卡死（宿主永远等不到 ack，guest 永远等不到 I/O）。

**How to apply:** 宿主在等待任何新盘的命令 ack 期间，必须继续对已经 open/RUN 的盘调用 `vca_blk_disk_service` 并 ring 各自的 done 门铃。`vca_blkboot.c` 的 `OpenDisk` 因此接收 `bootDisk/bootMedia`，在 ack 轮询循环里调用 `ServiceDisks`；修复后 dev1 的 CREATE ack 在毫秒级到达，ADD→END 仅 0.29 s（修复前 21 s）。

相关：[[vca2-no-card-ssd]]
