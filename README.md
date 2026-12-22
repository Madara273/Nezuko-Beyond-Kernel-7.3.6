<p align="center">
  <img src="assets/nezuko-banner.png" alt="Nezuko Kernel, dark gaming banner with a mysterious blue-eyed gaze" width="100%">
</p>

<p align="center">
  <strong>OnePlus 15/R · SM8850/45 / Canoe · OxygenOS</strong><br>
  Linux 6.12.122 · Android 16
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

The configuration is [nezuko-canoe_defconfig](arch/arm64/configs/nezuko-canoe_defconfig).

## Features

| Feature | Included work |
| :--- | :--- |
| **CASS + WALT** | CPU placement based on load, capacity and idle latency, integrated with Qualcomm WALT. |
| **Sakura I/O** | Default scheduler for non-zoned devices, with read preference, deadline aging and adaptive background writes. |
| **BBRv3** | Default TCP congestion control in the Canoe build configuration. |
| **Wi-Fi monitor + injection** | Onboard WCN7750 monitor mode and direct packet injection, with coexistence, channel-change and RX lifetime fixes. |
| **KernelSU Next** | Built-in root support, preinit integration and support for the Shinobi manager. |
| **NTSync** | NT synchronization primitives for compatible Wine userspace. |
| **C ashmem** | Memfd-compatible ioctls and the C implementation for builds without Rust. |
| **Device fixes** | UX memory pool references, camera name bounds, network sysctl registration and Macan device trees. |

> **Planned:** full Kali NetHunter support. Monitor mode and packet injection
> are already included for the onboard WCN7750.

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

The current build contains **679 unique modules**. Image contents, partition sizes,
archive signatures and checksums are checked before packaging reports success.

## Build

**Make**, with system Clang or the pinned Neutron Clang toolchain:

```sh
./build.sh
```

**Bazel / Kleaf**, after preparing the tools in [Bazel setup](bazel/README.md):

```sh
./nezuko-bazel-build
```

Both paths create a signed AnyKernel ZIP. Default archive directories:

| Build | Archive directory |
| :--- | :--- |
| Make | `../Nezuko/out/AnyKernel3` |
| Bazel | `out/canoe/AnyKernel3` |

The Bazel launcher reuses the local signing identity prepared by `build.sh`.

## Credits

Linux and Android common kernel contributors, Qualcomm, OnePlus OSS,
Sultan Alsawaf for CASS, Loukious for the Wi-Fi monitor/injection work,
Elizabeth Figura and NTSync contributors, KernelSU Next and AnyKernel3 contributors.
Sakura I/O comes from [Sakura.MTX-OP9-Pro](https://github.com/Madara273/Sakura.MTX-OP9-Pro).
The packet injection stability fixes also originate from Sakura.MTX [Sakura.MTX-OP9-Pro](https://github.com/Madara273/Sakura.MTX-OP9-Pro).

Kernel licensing is described in [COPYING](COPYING). Individual files retain
their license and author notices.

> [!WARNING]
> The SM8850 designation may be misleading, as it only refers to the base source tree used to develop the kernel.
> The kernel is currently configured for Macan.

Maintained by [Madara273](https://github.com/Madara273) ·
[ravenhoxs@gmail.com](mailto:ravenhoxs@gmail.com)
