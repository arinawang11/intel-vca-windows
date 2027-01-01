# intel-vca-windows

**English** | [简体中文](README.zh-CN.md)

A Windows x64 KMDF driver (`vcawf.sys`) and userspace C engine (VirtIO, `vcablk`, Wintun) for Intel VCA1 and VCA2 cards, along with unit tests and the hardware notes I wrote while bringing the cards up on Windows Server 2025.

If you just want a stable 24/7 host running VCA cards today, use the Linux port over at [arinawang11/intel-vca-linux](https://github.com/arinawang11/intel-vca-linux). This Windows tree is where I built out the ring-0/ring-3 split and got VCA2 booting over `vcablk` + Wintun.

## How it's split up

Intel's Linux stack shoves 18 modules into the kernel. On Windows I went the opposite direction and kept the KMDF driver as small as Windows lets you get away with:

- **Kernel driver (`driver/` -> `vcawf.sys`, KMDF 1.15, GPL-2.0-only)** only touches what requires ring 0: mapping BAR0 (`MmNonCached`) and BAR2 (`MmWriteCombined`) into userspace via MDLs, owning the WDF DMA enabler and contiguous DMA buffers, acking shared PLX DBIC INTx doorbells and waking userspace from a DPC, driving PLX GPIO resets (`Reset.c`, handling VCA1 VV vs VCA2 MV differences and the 2000 ms debounce), and programming PLX A-LUT / peer A-LUT windows (`Alut.c`).
  - One big bug I ran into early on: binding PLX PCI-to-PCI bridge functions (`10B5:8749`, `8717`, `87A0..B1`) in `vcawf.inf` stops Windows `pci.sys` from forwarding config cycles, so the entire downstream VCA node tree disappears. The current `vcawf.inf` leaves all bridges to `pci.sys` and only binds real endpoints/DMA functions.
- **Userspace engine (`engine/`, plain C + Wintun)** carries the actual protocols in ring 3: VirtIO rings and kvecs (`vca_vring.c`, `vca_kvec.c`, `vca_engine.c`), VirtIO-net bridged to a Wintun virtual adapter (`vca_net*.c`, `vca_tap.c`, `third_party/wintun/wintun.h`), the `vcablk` block backend (`vca_blk.c`, `vca_blk_media.c`), the host runner (`tools/t9_runner.c`), a software simulator (`vca_sim.c`), and 10 standalone unit tests (`tests/`).
- **Hardware and debug notes (`docs/`)**: PLX87xx registers, LBP node lifecycle, VirtIO VOP wire format, S2600WF notes, and 33 bring-up notes covering what actually worked and what broke (VCA2 blockio boot with ping + SSH on Windows Server 2025, VCA1 vs VCA2 GPIO differences, the A-LUT decimal trap, RID-LUT layout, IOMMU problems, `vop.ko` PLT32 relocations, and a `vcablk` deadlock).

## Where things actually stand

- `vcawf.sys` builds with zero errors on VS 2022 (17.14) + WDK 10.0.26100, binds both a VCA1 (`SUBSYS_1002`) and a VCA2 (`SUBSYS_1004`) in the same box with `problem=0`, and passes BAR mapping, GPIO reads, and card-type gating.
- On the userspace side, I have booted a VCA2 node over `vcablk` and brought up Wintun networking to the point where ping and SSH work from Windows Server 2025 (log in [docs/notes/vca2-ping-ssh-works.md](docs/notes/vca2-ping-ssh-works.md)).
- Treat this as a driver development / research repo, not a signed production installer. You have to enable Windows test signing (`bcdedit /set testsigning on`) and turn off VT-d / Kernel DMA Protection in BIOS because Windows doesn't have an equivalent of Linux's `pci_add_dma_alias` for PLX DMA aliasing.

## Layout

```text
├── driver/
│   ├── README.md            # WDK setup, test signing, INF bridge fix, bring-up log
│   ├── Driver.c / Device.c / Device.h
│   ├── Ioctl.c / Interrupt.c / Reset.c / Alut.c
│   ├── Public.h / VcaHw.h   # Shared IOCTL ABI & PLX/VCA hardware constants
│   ├── vcawf.inf            # Only binds endpoints/DMA, leaves PLX PCI bridges to pci.sys
│   ├── vcawf.vcxproj
│   └── build.cmd / build_manual.cmd
├── engine/
│   ├── build.cmd            # MSVC build for engine, unit tests, and t9_runner
│   ├── include/ & src/      # VirtIO ring, kvec, net, Wintun TAP, vcablk backend, simulator
│   ├── tests/               # 10 unit tests (blk, dp, guid, kvec, net, proto, sim, tap, vring)
│   ├── tools/t9_runner.c    # Windows host VCA runner
│   └── third_party/wintun/  # Wintun header (drop wintun.dll next to the exe at runtime)
└── docs/
    ├── spec/                # Architecture, PLX87xx, LBP, VirtIO VOP, S2600WF, VCA1 notes
    ├── linux-boot-path.md   # Node Linux boot path reference
    └── notes/               # 33 field bring-up & debug notes
```

## Building it

You need Visual Studio 2022 Build Tools (17.14), Windows SDK 10.0.26100, WDK 10.0.26100 (25H2), and the VS component `Component.Microsoft.Windows.DriverKit.BuildTools`. Don't mix in WDK 28000/26H1 with VS 2022; it won't match.

In BIOS, disable Secure Boot and VT-d / Kernel DMA Protection, then turn on test signing from an elevated CMD and reboot:

```bat
bcdedit /set testsigning on
```

Build and install the KMDF driver:

```bat
cd driver
build.cmd Debug
```

The package lands in `driver\bin\x64\Debug\vcawf\` (`vcawf.sys`, `vcawf.inf`, `vcawf.cat`). Trust the generated test cert and install via elevated PowerShell:

```powershell
Import-Certificate -FilePath driver\bin\x64\Debug\vcawf.cer -CertStoreLocation Cert:\LocalMachine\TrustedPublisher
pnputil /add-driver driver\bin\x64\Debug\vcawf\vcawf.inf /install
```

Build the userspace engine and unit tests:

```bat
cd engine
build.cmd
```

For real TAP networking, download the official x64 `wintun.dll` from [wintun.net](https://www.wintun.net/) and drop it next to the built executable.

For DriverStore cleanup (especially if upgrading past older INF builds), IOCTL details, and the P1/P2 hardware logs, see [driver/README.md](driver/README.md).

## License

GPL-2.0-only ([LICENSE](LICENSE)), since the register constants and protocol definitions come from the GPL-2.0 Intel VCA Software Stack.
