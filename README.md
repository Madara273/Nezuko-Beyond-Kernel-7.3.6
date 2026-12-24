<p align="center">
  <img src="assets/nezuko-banner.png" alt="Nezuko Kernel, dark gaming banner with a mysterious blue-eyed gaze" width="100%">
</p>

<p align="center">
  <strong>OnePlus 15/R · SM8850/45 / Canoe · OxygenOS</strong><br>
  Linux 7.3.6 · Android 16
</p>

<p align="center">
  <a href="#features">Features</a> ·
  <a href="#what-makes-nezuko-different">Why Nezuko</a> ·
  <a href="#build">Build</a> ·
  <a href="#credits">Credits</a>
</p>

Nezuko is a custom kernel for OnePlus 15/R, built around the Canoe platform and
Macan device layout. Qualcomm platform code and Oplus drivers live in the same
source tree as the Android common kernel, with matching modules and device trees.

This branch runs **Linux 7.3.6** on a phone that ships with Linux 6.12. The platform
code, the vendor modules and the Android vendor hooks were ported to the new kernel.
The kernel on the original base stays in the branch
[nezuko-6.12.122](https://github.com/Madara273/Nezuko-Beyond-Kernel-7.3.6/tree/nezuko-6.12.122).

> [!NOTE]
> Android starts and runs on Macan, but this branch is young and still being tested.
> Keep the `boot`, `vendor_boot` and `dtbo` images of a working kernel at hand.

The configuration is [nezuko-canoe_defconfig](arch/arm64/configs/nezuko-canoe_defconfig).

## Features

| Feature | Included work |
| :--- | :--- |
| **CASS + WALT** | CPU placement based on load, capacity and idle latency, integrated with Qualcomm WALT. |
| **BORE** | Earlier turns for short bursts of work, on top of EEVDF. CASS picks the CPU, BORE the order on it. |
| **Sakura I/O** | Default scheduler for non-zoned devices, with read preference, deadline aging and adaptive background writes. |
| **BBRv3** | Default TCP congestion control in the Canoe build configuration. TCP Prague, DualPI2 and CAKE are there as modules. |
| **MGLRU + swap** | Newer upstream work on page reclaim, swap-in and memory pressure accounting. |
| **LZ4 + zstd** | Development versions of LZ4 1.12.0 and of zstd after 1.6.0. |
| **LRNG** | Linux Random Number Generator v60 with the Jitter RNG and the scheduler as entropy sources. |
| **AutoFDO** | ThinLTO build guided by the Android 6.12 sample profile. |
| **Wi-Fi monitor + injection** | Onboard WCN7750 monitor mode and direct packet injection, with coexistence, channel-change and RX lifetime fixes. |
| **KernelSU Next + SUSFS** | Built-in root support with SUSFS v2.4.0, direct syscall hooks and preinit integration. |
| **NetHunter adapters** | RTL8812AU, RTL8814AU, AR9271 and MT7612U for Wi-Fi, USB Bluetooth, HackRF, Airspy and USB/IP as modules of `vendor_dlkm`. |
| **NTFS** | The new in-kernel driver with the upstream changes up to 7.5-rc1, as a module. |
| **NTSync** | NT synchronization primitives for compatible Wine userspace. |
| **C ashmem** | Memfd-compatible ioctls and the C implementation for builds without Rust. |
| **Device fixes** | UX memory pool references, camera name bounds, network sysctl registration and Macan device trees. |

> The firmware files of the external adapters are not part of the kernel, the
> Kali NetHunter module brings them.

## What makes Nezuko different

[GKI](https://source.android.com/docs/core/architecture/kernel/generic-kernel-image)
separates the generic kernel from hardware vendor modules through a stable KMI.
Nezuko uses those Android kernel foundations in a device-specific build:

* **Unified sources.** Qualcomm and Oplus drivers use native Kconfig and Kbuild,
  so changes can cover the scheduler, device drivers and platform code together.
* **Matching components.** The kernel, modules, DTB and DTBO are compiled together.
  Packaging checks module symbol CRCs and device load metadata.
* **Complete image builds.** `vendor_boot`, `vendor_dlkm` and `system_dlkm` are
  created from compiled outputs and device templates. The DTB goes into
  `vendor_boot`; DTBO is packaged separately.

The current build contains **707 unique modules**. Image contents, partition sizes,
archive signatures and checksums are checked before packaging reports success.

## Build

**Make**, with system Clang or the pinned Neutron Clang toolchain:

```sh
./build.sh
```

The script creates a signed AnyKernel ZIP in `../Nezuko/out/AnyKernel3`.

## Credits

Linux and Android common kernel contributors, Qualcomm, OnePlus OSS,
Sultan Alsawaf for CASS, Loukious for the Wi-Fi monitor/injection work,
Elizabeth Figura and NTSync contributors, KernelSU Next and AnyKernel3 contributors.
Masahito Suzuki for BORE, simonpunk for SUSFS, the BBR team at Google for BBRv3,
Oleksandr Natalenko and CachyOS for the ports of BBRv3 and BORE to new kernels,
Juhyung Park for the uname override and the LZ4 port, Stephan Müller for LRNG,
Yann Collet and the LZ4 and zstd developers, Namjae Jeon and the ntfs developers,
Barry Song and Kairui Song for the MGLRU work, the L4S team for TCP Prague,
Re4son and the Kali NetHunter developers for the injection patches.
Sakura I/O comes from [Sakura.MTX-OP9-Pro](https://github.com/Madara273/Sakura.MTX-OP9-Pro).
The packet injection stability fixes also originate from Sakura.MTX [Sakura.MTX-OP9-Pro](https://github.com/Madara273/Sakura.MTX-OP9-Pro).

Kernel licensing is described in [COPYING](COPYING). Individual files retain
their license and author notices.

> [!WARNING]
> The SM8850 designation may be misleading, as it only refers to the base source tree used to develop the kernel.
> The kernel is currently configured for Macan.

Maintained by [Madara273](https://github.com/Madara273) ·
[ravenhoxs@gmail.com](mailto:ravenhoxs@gmail.com)
