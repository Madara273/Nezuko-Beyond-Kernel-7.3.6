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
tools/bazel --host_jvm_args=-Xmx1024m run //:canoe_dist --make_jobs="$(nproc --all)" --jobs=1 -- --destdir="$PWD/out/canoe/dist"
```

The distribution contains `Image`, `vmlinux`, `System.map`, `dtb.img`,
`dtbo.img`, individual modules and their staging archive. Tool checkouts,
build output and Bazel convenience links are ignored by Git.

BTF generation for the large Wi-Fi module can need about 7 GiB of RAM;
allow sufficient swap as well.
