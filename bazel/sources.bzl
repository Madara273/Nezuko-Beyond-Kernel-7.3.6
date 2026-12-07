# SPDX-License-Identifier: GPL-2.0-only
"""Source files for drivers built by the unified kernel Kbuild."""

def kernel_sources(subpackages = []):
    native.filegroup(
        name = "kernel_sources",
        srcs = native.glob(
            ["**"],
            exclude = ["BUILD.bazel", "**/*.bzl", "**/.git/**"],
        ) + ["//{}:kernel_sources".format(package) for package in subpackages],
        visibility = ["//visibility:public"],
    )
