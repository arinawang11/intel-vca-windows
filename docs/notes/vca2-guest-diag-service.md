---
name: vca2-guest-diag-service
description: guest 没有可用网络/串口时，用 systemd oneshot 把 ip/lsmod/dmesg 写 /var/log，宿主 debugfs 直接读
metadata:
  node_type: memory
  type: project
  originSessionId: 320b5b35-cc81-452c-b0a5-b2b58fe5b7f9
  modified: 2026-11-13T08:06:33.098Z
---

排查 VCA2 上 guest 启动问题时，guest 既没有进得去的网络，也没有宿主侧可读的串口。可观测性的最小实现：在 guest rootfs 里注入一个 oneshot 服务，把状态写到 `/var/log/vca-diag.txt`，宿主停/不停后端都能用 `debugfs -c -R "cat ..."` 读出来。

注入的两个文件（用 `debugfs -w` 写，注意先 `e2fsck -fy` 回放 journal，见 [[vca2-debugfs-journal-replay]]）：

- `/etc/modules-load.d/vca-virtio.conf` → 一行 `vca_virtio_net`（vop 的 `depends` 已含它，但 initrd 阶段不一定按 modprobe 走，显式列一次更稳）；
- `/etc/systemd/system/vca-diag.service` + `multi-user.target.wants/` 下的 symlink：

```ini
[Unit]
Description=VCA boot diagnostics
After=network.target

[Service]
Type=oneshot
ExecStart=/bin/sh -c 'PATH=/usr/sbin:/usr/bin:/sbin:/bin; { echo "== cmdline"; cat /proc/cmdline; echo "== links"; ip -br link; echo "== net"; ls /sys/class/net; echo "== modules"; lsmod; echo "== dmesg tail"; dmesg | tail -100; } > /var/log/vca-diag.txt 2>&1'
```

**Why:** guest 的 `console=ttyS0` 只是 printk 的 legacy console，宿主没有对应读取工具；netsvc 在 guest 起来之前 offer 会 20 秒超时退出，所以"网络起来了"这件事只能由 guest 自己写盘。

**How to apply:** 提取分区（`dd bs=1M skip=101`，分区 2 从 105,906,176 开始）→ `e2fsck -fy` → `debugfs -w -R "write ..."` → `dd ... seek=101 conv=notrunc` 写回。宿主读取不必停后端，`dd` 直接读运行中的镜像即可（共享打开），读出来用 `debugfs -c` 跳过 bitmap 校验。

注意 guest 的 RTC 比真实时间慢（2026-11-13 实测慢约 1.5 小时），日志时间戳不能当"旧启动"的证据。
