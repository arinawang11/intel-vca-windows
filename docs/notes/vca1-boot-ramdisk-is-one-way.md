---
name: vca1-boot-ramdisk-is-one-way
description: VCA1 发 BOOT_RAMDISK 后 BIOS 永久卡在 BOOTING，不再响应任何 LBP 命令，只能物理断电恢复
metadata:
  node_type: memory
  type: project
  originSessionId: 175cf619-7b92-4a9e-9f2f-a1626de497b4
  modified: 2026-11-15T21:38:13.200Z
---

2026-11-16 实测：**VCA1（protocol 0.4）一旦收到 `BOOT_RAMDISK`(cmd 4)，BIOS 就离开握手循环进入
BOOTING，之后再不响应任何 LBP 命令。这是单向的，软件手段无法恢复。**

## 判据

正常可响应的节点：写 `SPAD[4]` 命令后，命令会被**消费**（回读为 0），`SPAD[2]` 翻转。
卡死后的节点：

```
SPAD[2] = 0x04000008   (BOOTING, 永不离开)
SPAD[4] = 0x00010002   (MAP_RAMDISK 命令原样留着，从未被读)
SPAD[5] = 0x0000001a   (请求的大小原样留着)
SPAD[7] = 0x00000000   (无错误码 —— 不是错误，是没在听)
```

即使把大小换回之前成功过的 26 MB 也一样不消费。`vca_lbpclear` 也无效
（它报 `card never returned to READY`，exit 5）。

## 恢复手段：只有物理断电

以下**全部无效**（2026-11-16 实测）：

- `vca_pulse.exe 'DEV_2954&SUBSYS_1002' 2`（经 function0，脉冲确实写入了
  `0x0fff -> 0x0eff -> 0x0fff`，回读确认生效，但节点不重启）
- 写 `SPAD[2] = 0` 强制清零（能写进去，但 BIOS 不重新初始化，SPAD[2] 保持 0）
- `vca_lbpclear`

## 关键坑：ramdisk 里必须放真正的 OS 镜像

`<repo>\tools\ramdisk_boot.cmd` 送的是 4 MiB 标记不是镜像，注释也写明
"neither boots an OS"。我送的是 `node_initramfs.img`（26 MB cpio newc，
magic `070701`）——**也不是引导镜像**。Intel VCA 软件指南（`vca-software-user-guide.txt:1511`）说：

> the vcactl utility takes the boot image and, with help from a **bootloader
> incorporated into the firmware on the card**, loads it into a RAM disk

即固件内置 bootloader 要加载的是**完整 OS 镜像**（baremetal image，如
`mint.vcad` 那种 GPT 磁盘镜像），不是内核 initramfs。cpio 送进去 BIOS 找不到
loader，就永久停在 BOOTING。`ramdisk_boot.cmd:31` 用 `0x4d5a9000`（"MZ"）做标记也印证
它期待的是 PE/EFI 类可执行头部。

**How to apply:** 在拿到真正的 VCA1 引导镜像之前，**不要再对任何还能工作的节点发
BOOT_RAMDISK** —— 一发就废掉一个节点，且只能靠物理断电救回。传输层验证
（MAP_RAMDISK → imgpush → BAR2 回读校验）已经完成且成功，不需要再重复。
详见 [[vca1-ramdisk-path-works]]。
