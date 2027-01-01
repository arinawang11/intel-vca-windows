# intel-vca-windows

**English** | [简体中文](README.zh-CN.md)

Clean-room **Windows x64 KMDF kernel driver (`vcawf.sys`)**, **userspace C protocol/VirtIO/BlockIO/Wintun engine**, unit test suite, and hardware reverse-engineering documentation for **Intel Visual Compute Accelerator (VCA1 / VCA2)** cards on Windows Server / Windows 10/11.

> Looking for the production **Linux 6.x / 7.0** 18-module driver stack? See the sibling repo: **[arinawang11/intel-vca-linux](https://github.com/arinawang11/intel-vca-linux)**.

## Architecture: Minimal Kernel Broker + Full Userspace Engine

Unlike Intel's legacy Linux stack (18 kernel modules), this Windows implementation deliberately splits kernel and userspace responsibilities:

1. **Kernel Driver (`driver/` → `vcawf.sys`, KMDF 1.15, GPL-2.0-only)** — does only what Windows requires in ring 0:
   - Maps BAR0 (non-cached MMIO) and BAR2 (write-combined aperture) into userspace via MDL;
   - Owns the WDF DMA enabler and allocates contiguous DMA buffers;
   - Acknowledges shared PLX DBIC INTx doorbells and wakes userspace via DPC;
   - Drives the PLX GPIO block (`Reset.c`) with exact VCA1 (VV) vs VCA2 (MV) reset/power-button semantics and 2000 ms debounce;
   - Programs PLX A-LUT & peer A-LUT translation windows (`Alut.c`).
   - **Critical Windows PnP fix in `vcawf.inf`**: explicitly excludes PLX PCI-to-PCI bridge functions (`10B5:8749` / `8717` / `87A0..B1`) so Windows `pci.sys` enumerates all downstream VCA node endpoints properly.
2. **Userspace Protocol Engine (`engine/` → C + Wintun)** — owns all VCA protocols cleanly in ring 3:
   - VirtIO ring & kvec transport (`vca_vring.c`, `vca_kvec.c`, `vca_engine.c`);
   - VirtIO-net dataplane bridged to a Windows Wintun virtual adapter (`vca_net*.c`, `vca_tap.c`, `third_party/wintun/wintun.h`);
   - `vcablk` block-device backend serving disk images over stdio (`vca_blk.c`, `vca_blk_media.c`);
   - Full host runner (`tools/t9_runner.c`), software simulator (`vca_sim.c`), and **10 C unit test suites** (`tests/`).
3. **Hardware Specs & Bring-up Notes (`docs/`)**:
   - Complete PLX87xx register map, LBP node lifecycle, VirtIO VOP wire protocol, S2600WF bring-up notes, and 33 curated hardware/debugging notes (including VCA2 blockio boot + ping + SSH verified on Windows, VCA1 vs VCA2 GPIO/reset differences, A-LUT decimal trap, RID-LUT topology, IOMMU interactions, `vop.ko` PLT32 relocations, and `vcablk` deadlock analysis).

## Project Status (Honest Engineering Assessment)

- **KMDF Driver (`vcawf.sys`)**: Builds cleanly on **VS 2022 (17.14) + WDK 10.0.26100**, binds both VCA1 (`SUBSYS_1002`) and VCA2 (`SUBSYS_1004`) endpoints simultaneously with `problem=0`, and passes P1/P2 hardware verification (BAR mapping, GPIO init/read, VCA1 vs VCA2 card-type gating).
- **Userspace Engine (`engine/`)**: VCA2 node boot via `vcablk` + Wintun networking (**ping & SSH verified** on Windows Server 2025; see [docs/notes/vca2-ping-ssh-works.md](docs/notes/vca2-ping-ssh-works.md)).
- **Experimental / Research Scope**: This is an engineering bring-up driver & userspace engine requiring Windows Test Signing (`bcdedit /set testsigning on`) and VT-d/IOMMU disabled during development (Windows lacks Linux's `pci_add_dma_alias` for PLX DMA aliasing). For turnkey 24/7 production multi-card operation, use [intel-vca-linux](https://github.com/arinawang11/intel-vca-linux).

## Repository Layout

```text
├── driver/
│   ├── README.md            # Detailed WDK build, test-sign, PnP bridge fix & verification log
│   ├── Driver.c / Device.c / Device.h
│   ├── Ioctl.c / Interrupt.c / Reset.c / Alut.c
│   ├── Public.h / VcaHw.h   # Shared IOCTL ABI & PLX/VCA hardware constants
│   ├── vcawf.inf            # Fixed INF (only binds endpoints/DMA, never PLX PCI bridges)
│   ├── vcawf.vcxproj
│   └── build.cmd / build_manual.cmd
├── engine/
│   ├── build.cmd            # MSVC build for engine, unit tests, and t9_runner
│   ├── include/ & src/      # VirtIO ring, kvec, net, Wintun TAP, vcablk backend, simulator
│   ├── tests/               # 10 standalone unit tests (blk, dp, guid, kvec, net, proto, sim, tap, vring)
│   ├── tools/t9_runner.c    # Full Windows host VCA runner
│   └── third_party/wintun/  # Wintun header (place wintun.dll next to executable at runtime)
└── docs/
    ├── spec/                # Architecture, PLX87xx, LBP lifecycle, VirtIO VOP, S2600WF, VCA1 assessment
    ├── linux-boot-path.md   # Node Linux boot path reference
    └── notes/               # 33 curated hardware bring-up & debugging field notes
```

## Build & Install Quick Start

### Prerequisites

- **Visual Studio 2022 Build Tools (17.14)** + **Windows SDK 10.0.26100** + **WDK 10.0.26100 (25H2)** + VS component `Component.Microsoft.Windows.DriverKit.BuildTools`.
- BIOS: disable **Secure Boot** and **VT-d / Kernel DMA Protection** on the dev machine.
- Enable Windows Test Signing (Administrator CMD, then reboot):
  ```bat
  bcdedit /set testsigning on
  ```

### Build KMDF Driver (`vcawf.sys`)

```bat
cd driver
build.cmd Debug
```

Output lands in `driver\bin\x64\Debug\vcawf\` (`vcawf.sys`, `vcawf.inf`, `vcawf.cat`). Import the generated test certificate and install:

```powershell
Import-Certificate -FilePath driver\bin\x64\Debug\vcawf.cer -CertStoreLocation Cert:\LocalMachine\TrustedPublisher
pnputil /add-driver driver\bin\x64\Debug\vcawf\vcawf.inf /install
```

### Build Userspace Engine & Unit Tests

```bat
cd engine
build.cmd
```

*(Place official `wintun.dll` x64 from [wintun.net](https://www.wintun.net/) beside the built runner when using live TAP networking.)*

See [driver/README.md](driver/README.md) for detailed PnP cleanup instructions, IOCTL contracts, and hardware verification logs.

## License

This repository is licensed under the **GNU General Public License v2.0 (`GPL-2.0-only`)** ([LICENSE](LICENSE)), as hardware register constants and protocol definitions derive from the Intel VCA Software Stack (`GPL-2.0`).
