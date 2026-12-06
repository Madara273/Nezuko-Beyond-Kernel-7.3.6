#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
# Author: Madara273 <ravenhoxs@gmail.com>
"""Merge Canoe device trees and package bootloader images."""

import argparse
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

SCRIPT_DIRECTORY = Path(__file__).resolve().parent
DEVICE_TREE_PREFIX = Path("arch/arm64/boot/dts/qcom")
REQUIRED_OVERLAYS = {"camera/alor-camera.dtbo", "synx/synx/canoe-synx.dtbo"}
EXPECTED_DTB_COUNT = 14
EXPECTED_DTBO_COUNT = 4
DTBO_PAGE_SIZE = 4096
OUTPUT_FILES = ("dtb", "dtb.img", "dtbo.img")

# Merge the compiled Canoe device trees and create DTB and DTBO images.
def build_device_tree_images(output, tools):
	boot = output.resolve()
	trees = boot / "dts/qcom"
	environment = os.environ.copy()
	environment["PATH"] = str(tools.resolve()) + os.pathsep + environment.get("PATH", "")
	with tempfile.TemporaryDirectory(prefix="canoe-dt-", dir=boot) as temporary:
		temporary = Path(temporary)
		techpacks = temporary / "techpacks"
		techpacks.mkdir()
		inputs = []
		selected = set()
		for entry in sorted((trees / "dtbs-list").read_text().splitlines()):
			relative = Path(entry).relative_to(DEVICE_TREE_PREFIX)
			if relative.parts[0] == "platform":
				continue
			path = trees / relative
			if not path.is_file():
				raise FileNotFoundError(path)
			destination = techpacks / relative
			destination.parent.mkdir(parents=True, exist_ok=True)
			destination.symlink_to(path)
			inputs.append(path)
			selected.add(relative.as_posix())
		if not inputs:
			raise RuntimeError("No Canoe techpack device trees were compiled")
		missing = REQUIRED_OVERLAYS - selected
		if missing:
			raise RuntimeError("Missing Canoe techpack trees: " + ", ".join(sorted(missing)))
		merged = temporary / "merged"
		merged.mkdir()
		subprocess.run(
			[
				sys.executable,
				str(SCRIPT_DIRECTORY / "merge_dtbs.py"),
				"-b",
				str(trees / "platform"),
				"-t",
				str(techpacks),
				"-o",
				str(merged),
				"--loglevel",
				"debug" if "1" in environment.get("KBUILD_VERBOSE", "") else "warn",
			],
			env=environment,
			check=True,
		)
		# The merger splits bases when overlays target individual SoC IDs.
		bases = sorted(merged.glob("*.dtb"))
		overlays = [
			merged / Path(line).name
			for line in (trees / "platform/oplus/dtbs-list").read_text().splitlines()
		]
		if len(bases) != EXPECTED_DTB_COUNT or len(overlays) != EXPECTED_DTBO_COUNT:
			raise RuntimeError(f"Unexpected Canoe trees: {len(bases)} DTBs, {len(overlays)} DTBOs")
		print(f"  CAT     {output / 'dtb.img'}", flush=True)
		with (temporary / "dtb.img").open("wb") as stream:
			for path in bases:
				with path.open("rb") as source:
					shutil.copyfileobj(source, stream)
		print(f"  COPY    {output / 'dtb'}", flush=True)
		shutil.copyfile(temporary / "dtb.img", temporary / "dtb")
		print(f"  DTBOIMG {output / 'dtbo.img'}", flush=True)
		subprocess.run(
			[
				sys.executable,
				str(SCRIPT_DIRECTORY / "mkdtboimg.py"),
				"create",
				str(temporary / "dtbo.img"),
				"--page_size=" + str(DTBO_PAGE_SIZE),
				*map(str, overlays),
			],
			check=True,
		)
		for name in OUTPUT_FILES:
			(temporary / name).replace(boot / name)

# Read the kernel boot output and device tree tool paths.
def parse_arguments():
	parser = argparse.ArgumentParser(description=__doc__)
	parser.add_argument("--output", required=True, type=Path)
	parser.add_argument("--tools", required=True, type=Path)
	return parser.parse_args()

# Build the device tree images from the command line options.
def main():
	args = parse_arguments()
	build_device_tree_images(args.output, args.tools)

if __name__ == "__main__":
	main()
