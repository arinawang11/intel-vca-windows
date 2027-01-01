---
name: vca2-blk-minors-6-8
description: 6.8 的 blk_mq_alloc_disk 不设置 disk->minors，device_add_disk 会静默 -EINVAL，盘不注册、零 I/O
metadata:
  node_type: memory
  type: project
  originSessionId: 320b5b35-cc81-452c-b0a5-b2b58fe5b7f9
  modified: 2026-11-13T06:58:52.871Z
---

移植 vcablk 到 6.8 时，`vcablk_disk_create()` 用 `blk_mq_alloc_disk()` 拿盘，但该函数不像老的 `alloc_disk(VCA_BLK_MINORS)` 那样设置 `disk->minors`（`__alloc_disk_node` 用 kzalloc 保持 0）。`device_add_disk()` 对"驱动自定 major + minors==0"直接 `WARN_ON(!disk->minors)` + `goto out_exit_elevator` 返回 `-EINVAL`。6.8 里 `add_disk()` 是 `static inline int __must_check`，`vcablk_disk_start()` 没检查返回值，于是：guest 侧 CMD_RUN 成功、页已 claim、host 侧 `status 0`，但盘从未注册，**零块 I/O**。

**Why:** 6.8 的 `device_add_disk()` 里 `disk_scan_partitions()` 只在注册成功后才执行，注册失败时没有任何日志（不检查 add_disk 返回值就完全静默）。

**How to apply:** `<repo>\src\modsrc\vca\blockio\vcablk\vcablk_disk.c` 在 `dev->queue = disk->queue;` 之后设置 `disk->minors = VCA_BLK_MINORS;`。修复后 OS 阶段首个请求就是 `READ lba 0`（分区扫描）。相关：[[vca2-blk-fetch-deadlock]]
