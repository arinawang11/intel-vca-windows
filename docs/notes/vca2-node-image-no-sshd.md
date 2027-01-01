---
name: vca2-node-image-no-sshd
description: 节点 Mint 镜像里根本没有 sshd，SSH 通路必须先改镜像才能实现
metadata:
  node_type: memory
  type: project
  originSessionId: 175cf619-7b92-4a9e-9f2f-a1626de497b4
  modified: 2026-11-14T09:04:39.259Z
---

2026-11-14 用 WSL+debugfs 直接扫 `F:\mint22\` 的 p2full / p2work / p2live 三个镜像，
`/usr/sbin` 下没有任何 ssh 相关二进制，`/lib/systemd/system` 无 `ssh.service`/
`sshd.service`，`/etc/ssh` 只有客户端 `ssh_config`（无 `sshd_config`）。

镜像里**有**的：`ip`、`busybox`、`nc`、`curl`、`bridge`、`route`、`dhcpcd`、`dnsmasq`、
`iptables`/`nft`、`systemd-networkd`，以及完整桌面用户空间（apparmor 加载 chrome/brave/cupsd）。

**Why:** 设定"可 ssh"目标时若假定节点自带 sshd，会卡在最后一公里。这不是网络通路问题，
是镜像缺包问题，且必须在构建镜像阶段解决（`F:\mint22\customize_rootfs.sh` 是入手点）。

**How to apply:** 做 SSH 通路前先确认镜像内 sshd 是否存在，别等链路通了才发现没有。
两条路：(a) 往镜像 rootfs 注入 openssh-server 并启用 `ssh.service`；
(b) 用镜像里已有的 `busybox nc` 做临时 shell 通道，先验证链路再补 sshd。

**注入时踩到的三个坑（2026-11-14 实录）：**
1. `debugfs write` 直接报 `Inode bitmap checksum does not match bitmap` 且
   "Filesystem not open" —— 镜像带 `needs_recovery` + `metadata_csum`。
   **必须先 `e2fsck -fy` 回放日志**，否则一步都写不进去。
2. 只拷 `/usr/sbin/sshd` 不够，`sshd -t` 会报 `Privilege separation user sshd
   does not exist`，还要 `/run/sshd` 目录，否则 `Missing privilege separation
   directory`。两者都补上后 `sshd -t` 才 rc=0。
3. 加用户时**别硬编码 UID/GID**：905-999 段在 Mint 22.1 里几乎被 systemd-*
   和 dnsmasq 占满，我第一次用 110/120 撞了 avahi/geoclue。用 awk 查空档后再写。
   验证手段是 `chroot <img> /usr/sbin/sshd -t`，比盲写可靠得多。

成品镜像 `F:\mint22\p2ssh.img`（由 p2live.img 复制而来，原镜像未动），已含
sshd 925512 B、ssh.service 自启链接、host key、`/etc/NetworkManager/system-connections/
vca-eth0.nmconnection`（10.0.2.15/24 gw 10.0.2.2）。
