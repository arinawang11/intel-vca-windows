---
name: vca2-vop-ko-plt32
description: VCA2 上本地重建的 vop.ko 一律启动失败的真因是 R_X86_64_PLT32 重定位
metadata:
  node_type: memory
  type: project
  originSessionId: 320b5b35-cc81-452c-b0a5-b2b58fe5b7f9
  modified: 2026-11-12T17:56:00.844Z
---

在 VCA2 节点（内核 4.14.20-1.2.3.26.vca）上，任何在本机 rebuild 的 `vop.ko` 都会让 guest 停在 `i7_READY 0x12020000 BOOTING_BLOCK_IO`，宿主后端日志表现为 UEFI 阶段服务 1225 个请求后 `destroy_devpage=1` → `acked END` → **再无 OS 阶段 re-claim**；而原厂字节（或原厂字节+补零）能正常进 OS 阶段。

真因：WSL 里的 binutils 2.42 把外部调用汇编成 `R_X86_64_PLT32`(4)，4.14.20 的加载器 `arch/x86/kernel/module.c` 只处理 `R_X86_64_PC32`(2)，直接 `pr_err("Unknown rela relocation: 4")` 并 `-ENOEXEC` 拒绝加载。厂商模块由 binutils 2.26 汇编，只有 PC32(2625 条)。guest 的 dmesg 被 `/usr/bin/vcadump loop` 写进保留页 `0x70000000`（`memmap=0x40000$0x70000000`），用 `vca_memdump ... 0x70000000 0x40000 raw` 就能看到这行报错——这是定位此类 guest 侧失败最快的取证途径。

修复：链接后把 `.rela.*` 里 type=4 改写成 2（`<repo>\user\stage\fix_plt32.pl`，经 `post_vop.sh` 调用）。上游 4.15 起 PLT32 与 PC32 同语义（S+A-P），改写等价；实测改写后 guest 正常进 OS 阶段并挂载 `vcablk0p2`。

验证要点：改完后 `readelf -rW` 不应再有 PLT32；`modprobe --dump-modversions` 与原厂一致；`-Wa,-mrelax-relocations=no` 无效（binutils 2.42 仍发 PLT32），必须后处理。

相关：[[vca2-vop-tx-wedge]]
