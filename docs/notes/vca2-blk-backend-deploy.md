---
name: vca2-blk-backend-deploy
description: be_blk.cmd 跑的是 C:\vca_p2\vca_blkboot.exe；重编后必须先覆盖它，否则所有调试都在旧二进制上
metadata:
  node_type: memory
  type: feedback
  originSessionId: 320b5b35-cc81-452c-b0a5-b2b58fe5b7f9
  modified: 2026-11-13T06:58:57.653Z
---

`C:\vca_p2\be_blk.cmd` 执行 `cd /d C:\vca_p2` 且 `PATH=C:\vca_p2;%PATH%`，因此调用的是 **C:\vca_p2\vca_blkboot.exe**，而不是 `<repo>\user\` 下的编译产物。2026-11-13 那次排查里，`C:\vca_p2` 的 exe 落后两天（11/11），导致新加的 OS 页等待逻辑和修复全部没生效，日志表现为 `acked END (2)` 后彻底静默。

**Why:** 二进制名相同、源码树在外盘，构建脚本 `<repo>\user\build_blkboot_now.cmd` 只在原地输出，没有部署步骤。

**How to apply:** 每次 `cmd /c <repo>\user\build_blkboot_now.cmd` 之后，先 `Copy-Item <repo>\user\vca_blkboot.exe C:\vca_p2\vca_blkboot.exe -Force` 并比对 SHA256，再冷启动。相关：[[vca2-blk-fetch-deadlock]]
