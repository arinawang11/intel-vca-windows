---
name: vca2-node-up-alut-decimal-trap
description: node_up.cmd 用 set /a 算 A-LUT 偏移会被 vca_regw 按十六进制误读，导致 A-LUT 静默未使能、BAR2 读回垃圾，伪装成 node1 硬件故障
metadata:
  node_type: memory
  type: project
  originSessionId: 175cf619-7b92-4a9e-9f2f-a1626de497b4
  modified: 2026-11-14T19:32:26.163Z
---

`node_up.cmd` 曾用 `set /a ALUT_OWN=REGBASE+0xC94` 算 A-LUT 使能寄存器偏移，但
`vca_regw.c:109` 用 `strtoul(argv[3], NULL, 16)` 解析，而 `set /a` 只输出**十进制字符串**。
于是 `0x3C000+0xC94` 变成字符串 `"248980"`，被读成 `0x248980` —— 超出 BAR0（len
`0x40000`），每次写入都返回 `ERROR_INVALID_PARAMETER(87)`。

**失败是静默的**：A-LUT 未使能不会阻止节点走到 `BOOTING_BLOCK_IO`，只是让 BAR2 每次
读取返回未映射数据。症状要到后端解析设备页时才出现，表现为一堆看似协议的垃圾值：
`version_frontend 2816435168 (want 4)` = `0xA7E5D2E0`、`num_devices 976528926`。
2026-11-15 据此误判 node1 为「function 级硬件故障」，是错的。

判据：`vca_mmio <DEV> <SUBSYS> <reg_base+0xC94>` 读 0 就是没使能。修好后 node1 一次
通过，`page ok: version 4 size 4096 devices 1`。

修法：偏移写字面量，不用 `set /a`（`0x3EC94/0x3FC94` port0，`0x3CC94/0x3DC94` port1），
并对两次 `vca_regw` 加 `if errorlevel 1 exit /b 1`，让失败停在原地而不是变成红鲱鱼。

同类陷阱：`vca_regw`/`vca_mmio`/`vca_bar2` 的偏移与值参数**全部**按 base-16 解析。

相关：[[vca2-rid-lut-topology]]、[[vca2-vcablk-adddisk-blocking]]
