---
name: vca2-blk-fetch-deadlock
description: destroy_devpage 后旧页 ring 被清成 0xFF 会让 vca_blk_req_fetch 永不返回，后端 100% CPU 且永远发现不了 OS 页
metadata:
  node_type: memory
  type: project
  originSessionId: 320b5b35-cc81-452c-b0a5-b2b58fe5b7f9
  modified: 2026-11-13T06:58:52.222Z
---

VCA2 后端在 `destroy_devpage=1` 之后仍会 ServiceDisks 旧页（设计上要维持 BIOS 阶段 I/O），但旧页已被前端销毁、内存读回全 0xFF。此时 `vcablk_ring.last_add = 0xFFFF`，而 `vca_blk_counter_add()` 的计数器域是 `[0, 2*num)`（`(cnt+1) & ((num<<1)-1)`），0xFFFF 可能根本不在域内 → `while (used != last_add)` 永远成立，`vca_blk_req_fetch` 每次返回满额垃圾请求，`vca_blk_disk_service` 的 `for(;;)` 不返回。

现象：后端进程单线程 97% CPU、stderr 持续刷 `vca_blk: rejected request: segs ... sector 18446744073709551615`，日志停在 `acked END (2)` 之后，永远不打印 `OS-phase device page`。

**Why:** 同一页面销毁后 ring 头不可能是合法计数器，消费端必须把这种头当作"无工作"。

**How to apply:** `<repo>\engine\src\vca_blk.c` 的 `vca_blk_req_fetch()` 入口已加 `if ((uint32_t)last_add >= ring->num * 2u) return 0;`。排查同类"后端卡死/看不到新页"问题时，先看进程 CPU 是否 100% 并检查 `blkboot_ab.err` 是否有全 FF 请求。相关：[[vca2-blk-minors-6.8]]、[[vca2-blk-backend-deploy]]
