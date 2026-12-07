# Canoe with Bazel

Kleaf builds the kernel and all drivers from this tree with
`arch/arm64/configs/nezuko-canoe_defconfig`. The module output list is in
`canoe_modules.bzl`; update it when the defconfig changes its module selection.

`dependencies.xml` pins the AOSP tool repositories used for verification
(Bazel 8.0.0, Clang r536225, Rust 1.82.0.p2). Prepare them in a separate directory:

```sh
kernel=/absolute/path/to/Nezuko-Kernel-SM8850-45273
mkdir -p /absolute/path/to/nezuko-bazel-tools
cd /absolute/path/to/nezuko-bazel-tools
repo init -u https://android.googlesource.com/kernel/manifest -b common-android16-6.12 --depth=1
cp "$kernel/bazel/dependencies.xml" .repo/manifests/nezuko-tools.xml
repo init -m nezuko-tools.xml
repo sync -c -j4
ln -s "$PWD/prebuilts" "$kernel/prebuilts"
ln -s "$PWD/external" "$kernel/external"
cd "$kernel"
./nezuko-bazel-build
```

The launcher builds the kernel, then creates `vendor_boot.img`,
`vendor_dlkm.img`, `system_dlkm.img`, `dtbo.img` and a signed AnyKernel ZIP.
The archive is in `out/canoe/AnyKernel3`; image validation reports and checksums
are in `out/canoe/module-images`. Signing uses the identity prepared by
`build.sh` in `${CANOE_BUILD_ROOT:-../Nezuko}/.sakura`.

`out/canoe/dist` contains `Image`, `vmlinux`, `System.map`, `.config`,
`dtb`, `dtb.img`, `dtbo.img`, `modules.order`, `vmlinux.symvers`,
`include/config/kernel.release`, individual modules and their staging archive.
Tool checkouts, build output and Bazel convenience links are ignored by Git.

The launcher defaults to all CPU threads and one Bazel action, with a 1 GiB
Java heap. Pass a make job count as the first argument, for example
`./nezuko-bazel-build 2`. BTF generation for the large Wi-Fi module can need
about 7 GiB of RAM even with one job; allow sufficient swap as well.
