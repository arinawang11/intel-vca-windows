---
name: vca1-gpio-writable-all-bits
description: "VCA1 的 GPIO 0x624 所有位都可写且保持；\"不可写\"是 PowerShell 把 0x624 当十进制传的假象"
metadata:
  node_type: memory
  type: project
  originSessionId: 175cf619-7b92-4a9e-9f2f-a1626de497b4
  modified: 2026-11-15T20:45:19.862Z
---

VCA1（VV）的 GPIO 块 BAR0+0x624 **不是只读**。实测 bit0/1/4/5/6/7/11 全部可写且能保持回读（`0x0FFF` → 写 `0x0FEF` → 读回 `0x0FEF`），电源位 8/9/10 同样可写。

2026-11-16 曾连续得出"复位位不可写 / GPIO 读法是缓存"的错误结论，真因是：

```powershell
$GPIO_REG = 0x624        # PowerShell int = 1572
& vca_regw.exe DEV SUBSYS $GPIO_REG 0x0DFF
# 实际调用：vca_regw DEV SUBSYS 1572 0x0DFF
# vca_regw 用 strtoul(arg, NULL, 16) 解析 → 偏移 0x1572 → 越界 → Win32 87
```

`vca_regw` 的 offset 与 value 都是**十六进制字符串**，而 PowerShell 把 int 字面量编组成十进制字符串。**所有传给原生 exe 的十六进制参数都必须用字符串**（`'0x624'`）或 `('0x{0:X}' -f $v)`。

**Why:** 这个假象会让排障者误判"主机侧没有复位通路"，从而放弃 node0 的直接救援。同一陷阱在 `node_up.cmd:179-186` 已用 `set /a` 的十进制输出记录过一次。

**How to apply:** 脚本里写 `$GPIO_REG = '0x624'`；写完必须检查 `$LASTEXITCODE`，`vca_regw` 失败返回 3 而不是 0。判断"位是否可写"要 write→read back，不能只看 exit code。相关：[[vca1-power-gpio-function0]]、[[vca1-jumper-short-fake-death]]。
