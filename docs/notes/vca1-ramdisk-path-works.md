---
name: vca1-ramdisk-path-works
description: VCA1 0.4 协议的 ramdisk 引导通路已端到端打通；BAR2 全 FF 的真因是 imgpush 窗口偏移算错，不是硬件
metadata:
  node_type: memory
  type: project
  originSessionId: 175cf619-7b92-4a9e-9f2f-a1626de497b4
  modified: 2026-11-15T21:15:03.854Z
---

VCA1（VV，protocol 0.4）**没有** `BOOT_BLOCK_IO`（cmd 13，那是 VCA2/1.2 才有的路径），
唯一可用的引导链是 `MAP_RAMDISK`(2) → 写 BAR2 → `BOOT_RAMDISK`(4)。2026-11-16 这条链已全部打通。

## 完整验证结果（node1，DEV_2955/SUBSYS_1002）

| 阶段 | 操作 | 结果 |
|---|---|---|
| 1 | SPAD[5]=4、SPAD[6]=0、SPAD[4]=`0x00010002` | `SPAD[2]=0x04000020`（i7_DONE，**这是成功态**）+ SPAD[5]=`0xa1322000` |
| 2 | `vca_imgpush` 推 4 MiB | `pushed 4194304 bytes, verify fails 0`，exit 0 |
| 3 | 抽样 BAR2 `0xB22000` | `0xa5000000 / a5000004 / ...`，与镜像"值=0xA5000000\|偏移"逐 dword 吻合 |
| 4 | SPAD[4]=`0x00000004` | `0x04000020`→`0x04000004`(BUSY)→`0x04000008`(BOOTING)，SPAD[4] 归零，SPAD[7]=0 无错误 |

第 4 步停在 BOOTING 是**正确结果**——探针镜像不是可引导镜像，固件找不到 loader 但既不报错也不退出。
传输层证明完毕。

## 关键坑 1：MAP_RAMDISK 的成功态是 i7_DONE 不是 BOOTING

`plx_lbp.c:489-491` 等的是 `PLX_LBP_i7_DONE | PLX_LBP_i7_ANY_ERROR`。看到 `0x04000020` 不要
判成"卡在莫名状态"，那是固件已经发布 ramdisk 地址了（读 SPAD[6]:SPAD[5]）。

## 关键坑 2：BAR2 全 FF 是 imgpush 的偏移 bug，不是 BAR2 坏

`vca_imgpush.c` 文件头注释写的是正确语义：

```
BAR2 offset = entry * segment_size + (addr & (segment_size-1))
```

但实现写成了 `(entry - firstEntry) * segSize + ...`，于是 entry 1 落到 entry 0 的 segment
（lower=0，读回全 FF），verify 报"lost"，让人误判 A-LUT 或 BAR2 硬件故障。2026-11-16 已修正为
`entry * segSize + ...`，与驱动 `plx_hw.c:601`
（`*addr_out = segment_id * segment_size + (addr & translation_mask)`）一致。

**判据：** BAR2 是不是好的，看 `0x800000 + (nodeAddr & 0x7FFFFF)`，不是看窗口起点。
某 entry 的 lower=0 时读回全 FF 是正常的。

## 关键坑 3：node2 的 A-LUT 全禁用却 BAR2 能读——A-LUT 不是 BAR2 通路的判据

node2 的 peer=0 表 entry0/entry1 都是 `control=0`（禁用），BAR2@0 却返回真实数据
（`0xf000eef3`）。因为驱动 `_plx_a_lut_enable()` 在初始化时就给 device page 建好映射，
且 `plx_add_a_lut_entry()` 按需增量映射。所以"读取到非 FF"不能反推 A-LUT 条目状态。

**判活 BAR2 的唯一可靠方法：** 写一个模式再读回（`vca_bar2 w <off> <val> <n>`），
不要只看读到的值像不像数据。

相关：[[vca1-node0-firmware-never-starts]]、[[vca2-rid-lut-topology]]、[[vca1-spad5-is-gold-flag-not-ddr]]、[[vca1-lbp-handshake-slot-id]]
