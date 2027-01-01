---
name: vca-whole-machine-no-healthy-reference
description: "本机 6 个 VCA 端点里只有 VCA1 node2 活着（gen3 x4），VCA2 三个节点全死，\"VCA2 是健康参照\"是错的前提"
metadata:
  node_type: memory
  type: project
  originSessionId: 175cf619-7b92-4a9e-9f2f-a1626de497b4
  modified: 2026-11-17T11:03:27.944Z
---

**「VCA2 是健康参照、VCA1 坏了」这个贯穿多轮排查的前提是错的。** 2026-11-17 全量实测：

| 端点 | `reg_base+0x78` | 链路 | `SPAD[2]` |
|---|---|---|---|
| VCA1 node0 | `0x00010000` | gen1 **x0** | `0x00000000` |
| VCA1 node1 | `0x00010000` | gen1 **x0** | `0x00000000` |
| **VCA1 node2** | **`0x00430000`** | **gen3 x4** | **`0x04000001` (i7_UP)** |
| VCA2 node0 | `0x00010000` | gen1 **x0** | `0x00000000` |
| VCA2 node1 | `0x00010000` | gen1 **x0** | `0x00000000` |
| VCA2 node2 | `0x00010000` | gen1 **x0** | `0x00000000` |

**整机唯一活着的节点是 VCA1 node2。VCA2 比 VCA1 还惨（三个全死）。** 所以任何「照 VCA2 的样子修 VCA1」的思路都不成立——不存在可用于对照的已点亮卡。

**官方判活判据**（`plx_main.c:868-886` `plx_check_node_link_state`）：必须 `width != 0` **且** `gen == 3`。只看 `0x78` 的 `0x00010000`（gen1 x0）就是明确 dead。`+0x160` 在活节点读 `0`、死节点读 `0x00020000`，但驱动里没有任何定义，只能当旁证。

**node2 虽然链路通，但它不是救援入口**：`vca_dpdump` 显示 `version_card 0x00000000`、`mac 00:00:00:00:00:00`、`h2c_config_db -1` → 卡侧驱动没跑、没有 OS、没有网络。它停在「i7 上电」这一步，宿主从未发出握手。

相关：[[vca1-spad2-bit-layout-wrong]]、[[vca1-node0-proven-dead]]、[[vca1-node0-link-width-zero]]
