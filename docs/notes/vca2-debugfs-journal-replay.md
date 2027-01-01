---
name: vca2-debugfs-journal-replay
description: 用 debugfs 往 .vcad 的 rootfs 注入文件前必须先 e2fsck -fy 回放日志，否则 guest 挂载时日志回放会丢弃新 inode
metadata:
  node_type: memory
  type: project
  originSessionId: 320b5b35-cc81-452c-b0a5-b2b58fe5b7f9
  modified: 2026-11-12T20:10:15.393Z
---

VCA2 节点镜像（`.vcad` 的 rootfs 分区，LBA 206848 起，ext4 metadata_csum）在未经正常关机时带 `needs_recovery`。此时用 WSL1 `debugfs -w -R "write ..."` 注入文件，新分配的 inode 与块位图**不进日志**；guest 启动挂载时内核先回放日志，把该 inode 表块恢复成旧状态（新 inode 变成 free），目录项却还在 → 读文件返回 EUCLEAN，systemd 报 `vca-d2.service unreadable, ignoring: Structure needs cleaning`，且 `e2fsck -fn`（跳过日志回放）看不出问题。

**Why:** 2026-11-13 实测：注入 vca-d2.service/vca-d2.sh 后 `-fn` 只报 free blocks 差 1，看似干净；guest 却读不出单元。离线 `e2fsck -fy` 回放后立即报 `has deleted/unused inode 141624/141674`，证实回放覆盖了注入结果。

**How to apply:** 注入流程固定为三步：① `e2fsck -fy rootfs.img`（回放日志、清 needs_recovery）；② debugfs 注入 + `sif` 设权限；③ `e2fsck -fn` 验证后 `dd ... seek=101 conv=notrunc` 写回 `.vcad`。验证成功的判据：guest 日志出现 `vca-d2: mounted /dev/vcablk1`，且宿主 trace 中写入扇区数与文件 extent（block×8=LBA）逐一对上。相关：[[vca2-no-card-ssd]]、[[vca2-vcablk-adddisk-blocking]]
