---
name: vca2-esp-never-had-iommu-off
description: 活跃镜像 mint22b.vcad 的 ESP 已带 intel_iommu=off（6.8 内核）；C:\vca_p2\esp*.img 那批是过时备份，别拿它们判断现状
metadata:
  node_type: memory
  type: project
  originSessionId: 175cf619-7b92-4a9e-9f2f-a1626de497b4
  modified: 2026-11-14T09:33:14.736Z
---

**结论（2026-11-14 实测，推翻了同日的早期误判）：**
正在使用的镜像 `F:\mint22\mint22b.vcad` 是 **GPT 盘**：
- p1 = 100 MB FAT32 ESP（label `VCAESP`），里面有 6.8 内核 + `intel_iommu=off`
- p2 = 9 GB ext4 `mintroot`，Block count 2359296

ESP 里的 `grub.cfg` 实际内容：
```
menuentry "Mint 22.1 on VCA (6.8.0-149-generic)" {
    linux /vmlinuz-6.8.0-149-generic root=/dev/vcablk0p2 rw crashkernel=128M
          rd.shell 'memmap=0x40000$0x70000000' console=ttyS0,115200n8 intel_iommu=off
    initrd /initramfs-6.8.0-149.img
}
```

**Why 这条记忆曾经写错：** 我先用 grep 扫了 `C:\vca_p2\esp*.img` 那 25 个文件，全部显示
无 `intel_iommu=off` 且都是 4.14 内核，于是断言"ESP 从未带此参数、eth0 起不来的真因"。
**那些是 11-13 之前的历史备份，不是活跃镜像里的 ESP。** 活跃 ESP 必须通过
`losetup -P` 挂 `mint22b.vcad` 的 p1 分区才能看到。

**How to apply:** 判断节点启动参数时，**只认 `losetup -f --show -P <vcad>` 后
`/dev/loopNp1` 里的内容**，不要 grep `esp*.img` 那批文件。同理，判断 rootfs 内容
要看 `/dev/loopNp2`，而不是裸 ext4 的 `p2*.img`（那些是不带分区表的导出副本，
尺寸差 105,906,176 B 正好是 ESP 窗口）。guest dmesg 里历史的 DMAR 故障记录
（2026-11-08）早于这次 ESP 修正，不能用来推断现状。
